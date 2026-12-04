/*-------------------------------------------------------------------------
 *
 * tuplestore.c
 *	  튜플 임시 저장을 위한 범용 루틴.
 *
 * 이 모듈은 Materialize 노드, CTE 스캔 등을 위한 튜플 임시 저장을 다룬다.
 * 본질적으로 tuplesort.c를 단순화한 버전으로, 튜플을 정렬하지 않고 튜플
 * 시퀀스를 저장했다가 그대로 다시 내놓기만 할 수 있다.  하지만 정렬이 필요
 * 없으므로 시퀀스가 모두 쓰이기 전에 읽기를 시작할 수 있다.  이는 특히
 * 커서에 유용한데, 기반 스캔을 끝까지 처리하지 않고도 쿼리에서 이미 스캔한
 * 부분 안에서 임의 접근을 할 수 있게 해 주기 때문이다.  또한 서로 독립된
 * 여러 읽기 포인터를 지원할 수 있다.
 *
 * 데이터가 호출자가 지정한 공간 한도를 넘으면 임시 파일을 사용해 데이터를
 * 다룬다.
 *
 * tuplestore에 허용되는 (대략적인) 메모리 양은 호출자가 킬로바이트 단위로
 * 지정한다.  maxKBytes를 넘지 않는 한 튜플을 받아들여 메모리 내 배열에
 * 그냥 저장한다.  maxKBytes를 넘으면 모든 튜플을 임시 파일로 덤프하고
 * 이후 필요할 때 그 파일에서 읽는다.  그 뒤에는 덤프로 비워진 공간이 N번째
 * 행마다 그 행의 파일 위치를 담아, seek가 읽기 포인터부터 파일을 차례로
 * 훑는 대신 가장 가까운 알려진 위치에서 시작할 수 있게 한다.
 *
 * tuplestore는 생성 시 0번 읽기 포인터 하나를 지원한다.  추가 읽기
 * 포인터는 tuplestore_alloc_read_pointer로 만들 수 있다.  마크/복원 동작은
 * 읽기 포인터를 복사하는 방식으로 지원한다.
 *
 * 호출자가 역방향 스캔 기능을 요청하면 임시 파일을 정방향과 역방향 스캔이
 * 모두 가능한 형식으로 쓴다.  그렇지 않으면 정방향 스캔만 허용된다.  역방향
 * 스캔 요청은 tuplestore에 튜플을 넣기 전에 해야 한다.  되감기는 보통
 * 허용되지만 tuplestore_set_eflags로 끌 수 있다.  모든 읽기 포인터에 대해
 * 되감기를 끄면 메모리 사용을 최소화하도록 tuplestore를 가장 오래된 읽기
 * 지점에서 자를 수 있게 된다.  (실제로 자르기가 일어나려면 호출자가
 * 적절한 시점에 tuplestore_trim을 명시적으로 호출해야 한다.)
 *
 * 참고: TSS_WRITEFILE 상태에서 임시 파일의 seek 위치는 현재 쓰기 위치이거나
 * put이 실패한 튜플 안(putstart_file 참조)이며, tuplestore의 쓰기 위치
 * 변수는 최신으로 유지되지 않는다.  마찬가지로 TSS_READFILE 상태에서 임시
 * 파일의 seek 위치는 활성 읽기 포인터의 위치이며, 그 읽기 포인터는 최신으로
 * 유지되지 않는다.  다른 상태로 전환하거나 다른 읽기 포인터를 활성화하기
 * 전에 BufFileTell()로 해당 변수를 갱신한다.
 *
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/backend/utils/sort/tuplestore.c
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include <limits.h>

#include "access/htup_details.h"
#include "commands/tablespace.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "storage/buffile.h"
#include "storage/fd.h"
#include "utils/guc.h"
#include "utils/memutils.h"
#include "utils/resowner.h"
#include "utils/tuplestore.h"


/*
 * Possible states of a Tuplestore object.  These denote the states that
 * persist between calls of Tuplestore routines.
 */
typedef enum
{
	TSS_INMEM,					/* Tuples still fit in memory */
	TSS_WRITEFILE,				/* Writing to temp file */
	TSS_READFILE,				/* Reading from temp file */
} TupStoreStatus;

/*
 * BufFileTell이 보고하는 위치는 그 세그먼트 안에서 1GB 미만이므로,
 * posindex 항목이나 backlenpos에서 그 오프셋은 32비트에 담긴다;
 * tell_tuple_pos는 그래도 이를 검사한다.
 */
typedef struct
{
	int32		file;			/* 임시 파일 번호 */
	uint32		offset;			/* 파일 내 바이트 오프셋 */
} TSFilePos;

/*
 * 단일 읽기 포인터의 상태.
 *
 * eflags는 이 포인터에 필요한 기능 플래그를 나타낸다(포인터마다 다를 수
 * 있다).
 *
 * eof_reached는 포인터가 EOF로 이동했을 때, 예컨대 정방향 읽기가 다음
 * 튜플을 가져오지 못했을 때 true로 설정된다.  이것이 true인 동안 포인터의
 * 읽기 위치는 암묵적으로 쓰기 위치와 같으며, row/current/file/offset을
 * 유지하지 않는다.  이 규칙 덕분에 쓸 때마다 그런 읽기 포인터를 갱신하지
 * 않아도 된다.
 *
 * row는 이 포인터가 다음에 읽을 레코드의 절대 행 번호로, tuplestore 생성
 * 또는 tuplestore_clear() 이후 처음 삽입된 레코드를 0으로 하여 센다.
 * (tuplestore_trim()은 이전 행들을 접근할 수 없게 만들기는 하지만 행
 * 번호를 다시 매기지는 않는다는 점에 유의하라.)
 *
 * current는 INMEM 상태에서만 유효하다: 메모리 내 배열에 대한 인덱스로
 * 나타낸 포인터의 현재 읽기 위치이다.
 *
 * file/offset은 INMEM이 아닌 상태에서 유효하다: 하위 BufFile에서의 포인터의
 * 현재 읽기 위치를 나타낸다.  WRITEFILE 상태에서는 모든 포인터의 file/offset
 * 필드가 유효하다.  READFILE 상태에서는 비활성 읽기 포인터의 file/offset이
 * 유효하지만, 활성 읽기 포인터는 암묵적으로 임시 파일의 seek 위치와 같은
 * 위치를 가지며, 그 file/offset 필드는 갱신하지 않는다.  undo_failed_put()이
 * 도중에 실패한 덤프를 마칠 때까지, 아직 메모리에 있는 행에 놓인 포인터는
 * 계속 current를 사용한다.
 */
typedef struct
{
	int			eflags;			/* capability flags */
	bool		eof_reached;	/* read has reached EOF */
	int64		heldblk;		/* BufFile에서 점유한 파일 블록, 없으면 -1 */
	/* 파일 위치 backlenpos 바로 앞의 길이 워드; 없으면 -1 */
	TSFilePos	backlenpos;
	unsigned int backlen;
	/* remaining fields are only valid when !eof_reached */
	int64		row;			/* next absolute row number to read */
	/* fields only valid in INMEM state: */
	int			current;		/* next array index to read */
	/* fields only valid in WRITEFILE/READFILE state: */
	int			file;			/* temp file# */
	pgoff_t		offset;			/* byte offset in file */
} TSReadPointer;

/*
 * Private state of a Tuplestore operation.
 */
struct Tuplestorestate
{
	TupStoreStatus status;		/* enumerated value as shown above */
	int			eflags;			/* capability flags (OR of pointers' flags) */
	bool		backward;		/* store extra length words in file? */
	bool		interXact;		/* keep open through transactions? */
	bool		usedDisk;		/* used by tuplestore_get_stats() */
	int64		maxSpace;		/* used by tuplestore_get_stats() */
	int64		availMem;		/* remaining memory available, in bytes */
	int64		allowedMem;		/* total memory allowed, in bytes */
	int64		tuples;			/* number of tuples added */
	BufFile    *myfile;			/* underlying file, or NULL if none */
	MemoryContext context;		/* memory context for holding tuples */
	ResourceOwner resowner;		/* resowner for holding temp files */

	/*
	 * These function pointers decouple the routines that must know what kind
	 * of tuple we are handling from the routines that don't need to know it.
	 * They are set up by the tuplestore_begin_xxx routines.
	 *
	 * (Although tuplestore.c currently only supports heap tuples, I've copied
	 * this part of tuplesort.c so that extension to other kinds of objects
	 * will be easy if it's ever needed.)
	 *
	 * Function to copy a supplied input tuple into palloc'd space. (NB: we
	 * assume that a single pfree() is enough to release the tuple later, so
	 * the representation must be "flat" in one palloc chunk.) state->availMem
	 * must be decreased by the amount of space used.
	 */
	void	   *(*copytup) (Tuplestorestate *state, void *tup);

	/*
	 * Function to write a stored tuple onto tape.  The representation of the
	 * tuple on tape need not be the same as it is in memory; requirements on
	 * the tape representation are given below.  After writing the tuple,
	 * pfree() it, and increase state->availMem by the amount of memory space
	 * thereby released.
	 */
	void		(*writetup) (Tuplestorestate *state, void *tup);

	/*
	 * 저장된 튜플을 테이프에서 메모리로 다시 읽어 오는 함수.  'len'은 이미
	 * 읽은 저장 튜플의 길이이다.  palloc된 사본을 만들어 반환하고, 소비한
	 * 메모리 공간만큼 state->availMem을 줄인다.  'forward'는 테이프가
	 * 어디에 위치해 있는지를 말한다; 아래 참조.
	 */
	void	   *(*readtup) (Tuplestorestate *state, unsigned int len,
							bool forward);

	/*
	 * INMEM 상태이면 이 배열은 메모리 내 튜플에 대한 포인터를 담고 있다.
	 * 파일로의 덤프가 성공하고 나면 이 배열은 posindex에 넘겨주었거나
	 * 해제하여 NULL이다.
	 *
	 * memtupdeleted > 0이면, 처음 memtupdeleted개의 포인터는
	 * tuplestore_trim() 동작으로 이미 해제되었지만, 나머지 포인터를 앞으로
	 * 당기는 수고는 아직 들이지 않은 것이다.  이 사용되지 않는 포인터들은
	 * 잘못된 접근을 잡아내기 위해 NULL로 설정된다.  memtupcount가 이
	 * 삭제된 포인터들을 포함한다는 점에 유의하라.
	 */
	void	  **memtuples;		/* array of pointers to palloc'd tuples */
	int			memtupdeleted;	/* the first N slots are currently unused */
	int			memtupcount;	/* number of tuples currently present */
	int			memtupsize;		/* allocated length of memtuples array */
	bool		growmemtuples;	/* memtuples' growth still underway? */

	/*
	 * heldtuple is the last tuple released by tuplestore_trim(), if any.  It
	 * is no longer in the store, but a caller may still have it in a slot, so
	 * we free it only at the next trim that releases more tuples, or when the
	 * tuples are dumped to a file or the store is cleared or ended.
	 */
	void	   *heldtuple;

	/*
	 * rowstrimmed is the total number of rows removed by tuplestore_trim(),
	 * which is also the absolute row number of the oldest row still stored.
	 * In INMEM state it includes rows whose memtuples[] slots are counted in
	 * memtupdeleted but not yet slid out, so memtuples[0] has absolute row
	 * number rowstrimmed - memtupdeleted.  In file states it is the absolute
	 * row number of the first row in the file.
	 */
	int64		rowstrimmed;	/* number of rows trimmed so far */

	/*
	 * These variables are used to keep track of the current read and write
	 * positions; the read positions are in the read pointers.
	 *
	 * In state WRITEFILE, the current file seek position is the write point;
	 * in state READFILE, the write position is remembered in writepos_xxx.
	 * (The write position is the same as EOF, but since BufFileSeek doesn't
	 * currently implement SEEK_END, we have to remember it explicitly.)
	 */
	TSReadPointer *readptrs;	/* array of read pointers */
	int			activeptr;		/* index of the active read pointer */
	int			readptrcount;	/* number of pointers currently valid */
	int			readptrsize;	/* allocated length of readptrs array */

	int			writepos_file;	/* file# (valid if READFILE state) */
	pgoff_t		writepos_offset;	/* offset (valid if READFILE state) */

	/*
	 * 파일 상태에서 posindex[idx]는 절대 행 rowstrimmed + (idx << posshift)의
	 * 파일 위치이다.  tuples 미만 행에 대한 항목만 유효하다.  이는
	 * availMem에 계상된다.  64비트 빌드에서는 memtuples 배열을 넘겨받는
	 * 것으로 시작한다.  파일 상태에서는 늘 NULL이 아니다.
	 */
	TSFilePos  *posindex;		/* (1 << posshift)번째 행마다의 위치 */
	int			posindexsize;	/* posindex 배열의 할당된 길이 */
	int			posshift;		/* posindex 항목 사이 행 수의 log2 */

	/* 쓰기 쪽이 BufFile에서 점유한 블록, 또는 -1; hold_block() 참조 */
	int64		writeblk;

	/*
	 * putstart는 put이나 덤프가 파일에 쓰고 있는 행이 시작된 위치이다.
	 * puttuple은 진행 중인 put의 튜플이다.  실패한 put은 undo_failed_put()을
	 * 위해 둘 중 어느 것이든 설정된 채로 남길 수 있다.  진행 중인 put이
	 * 없으면 둘은 -1과 NULL이다.
	 */
	int			putstart_file;
	pgoff_t		putstart_offset;
	void	   *puttuple;
};

/*
 * memtuples 배열의 초기 크기; ALLOCSET_SEPARATE_THRESHOLD보다 커야 한다.
 * grow_memtuples()의 주석 참조.
 */
#define TUPLESTORE_INITIAL_MEMTUPSIZE \
	Max(16384 / sizeof(void *), ALLOCSET_SEPARATE_THRESHOLD / sizeof(void *) + 1)

/* posindex가 이 행의 파일 위치를 보관하는가? */
#define TUPPOS_WANTED(state,row) \
	((((row) - (state)->rowstrimmed) & (((int64) 1 << (state)->posshift) - 1)) == 0)

/* grow_posindex가 할당자의 청크 헤더를 위해 남겨 두는 work_mem 바이트 */
#define POSINDEX_CHUNK_SLOP		64

#define COPYTUP(state,tup)	((*(state)->copytup) (state, tup))
#define WRITETUP(state,tup) ((*(state)->writetup) (state, tup))
#define READTUP(state,len,forward)	((*(state)->readtup) (state, len, forward))
#define LACKMEM(state)		((state)->availMem < 0)
#define USEMEM(state,amt)	((state)->availMem -= (amt))
#define FREEMEM(state,amt)	((state)->availMem += (amt))

/*
 * 도중에 실패한 put으로, undo_failed_put()이 할 일이 남은 상태: 해제할 그
 * 튜플, putstart_file로 잘라낼 쓰기, 또는 덤프가 파일에 다 쓰지 못한 메모리의
 * 행들(끝난 덤프는 memtuples를 NULL로 남긴다).
 */
#define PUT_FAILED(state) \
	((state)->puttuple != NULL || (state)->putstart_file >= 0 || \
	 ((state)->status != TSS_INMEM && (state)->memtuples != NULL))

/*--------------------
 *
 * 튜플의 테이프상 표현에 관한 참고 사항:
 *
 * 저장된 튜플의 첫 "unsigned int"는 자기 자신을 포함한 튜플의 테이프상 전체
 * 크기여야 한다(따라서 0이 되는 일은 없다). 저장된 튜플의 나머지 부분은 튜플의
 * 메모리 내 표현과 같을 수도 있고 다를 수도 있다 --- 필요한 변환은 무엇이든
 * writetup과 readtup 루틴의 몫이다.
 *
 * state->backward가 true이면, 튜플의 저장된 표현 뒤에 길이의 복사본인 또 하나의
 * "unsigned int"가 따라와야 한다 --- 따라서 실제로 사용하는 테이프 공간 전체는
 * 저장된 길이 값보다 sizeof(unsigned int)만큼 더 크다. 이것으로 역방향 읽기가
 * 가능하다. state->backward가 설정되지 않았으면 write/read 루틴은 여분의 길이
 * 워드를 생략해도 된다.
 *
 * writetup은 튜플 데이터뿐 아니라 두 길이 워드도 쓸 것으로 기대된다. readtup이
 * 호출될 때 테이프는 앞쪽 길이 워드 바로 뒤에 위치해 있다; readtup은 튜플
 * 데이터를 읽고 뒤쪽 길이 워드(있다면)를 지나 전진해야 한다. 역방향으로 읽을
 * 때는 대신 뒤쪽 길이 워드 바로 뒤에 위치한 상태로 호출되며, 위치를 옮기지 않고
 * 그 워드 앞의 튜플 데이터를 읽어야 한다.
 *
 * write/read 루틴은 필요하면 Tuplestorestate 레코드에 저장된 튜플 설명 데이터를
 * 활용할 수 있다. 또한 해제하거나 소비한 메모리 공간(테이프 공간이 아니다!)만큼
 * state->availMem을 조정할 것으로 기대된다. writetup과 readtup 어느 쪽에도 오류
 * 반환은 없다; 실패하면 ereport()해야 한다.
 *
 *
 * 메모리 소비량 계산에 관한 참고 사항:
 *
 * 튜플에 할당된 공간과 더불어, 가변 크기 배열 memtuples와 posindex가 사용하는
 * 공간을 maxKBytes 한도에 대해 계산에 넣는다. BufFile의 버퍼는 계산에 넣지
 * 않는다. 쓰기 쪽과 각 읽기 포인터는 블록을 많아야 하나씩 점유한다
 * (hold_block() 참고). BufFile은 버퍼 풀이 점유된 블록마다 하나씩에
 * temp_file_extra_buffers개를 더한 수보다 적을 때만 새 버퍼를 할당한다. 읽기
 * 포인터 배열의 크기도 신경 쓰지 않는다.
 *
 * 원래 요청한 크기가 아니라 실제로 사용한 공간(GetMemoryChunkSpace가 보여주는
 * 대로)을 계산에 넣는다는 점에 유의하라. palloc이 상당한 오버헤드를 더할 수
 * 있으므로 이는 중요하다. palloc 할당 블록에서 낭비되는 공간은 계산에 넣지
 * 않으므로 완전한 해답은 아니지만, 7.3 이전에 하던 방식보다는 훨씬 낫다.
 *
 *--------------------
 */


static Tuplestorestate *tuplestore_begin_common(int eflags,
												bool interXact,
												int maxKBytes);
static void tuplestore_puttuple_common(Tuplestorestate *state, void *tuple);
static void dumptuples(Tuplestorestate *state);
static void begin_posindex(Tuplestorestate *state);
static void end_posindex(Tuplestorestate *state);
static void grow_posindex(Tuplestorestate *state);
static TSFilePos tell_tuple_pos(Tuplestorestate *state);
static void note_tuple_pos(Tuplestorestate *state, int64 row, TSFilePos pos);
static void seek_nearest_known(Tuplestorestate *state, int64 row);
static void release_heldtuple(Tuplestorestate *state);
static void switch_to_readfile(Tuplestorestate *state);
static void undo_failed_put(Tuplestorestate *state);
static bool step_record_forward(Tuplestorestate *state);
static void forget_held_blocks(Tuplestorestate *state);
static void hold_block(Tuplestorestate *state, int ptr, int64 blk);
static inline void follow_block(Tuplestorestate *state, int ptr, int64 blk);
static void hold_pointers_at(Tuplestorestate *state, int current, int64 blk);
static bool step_record_backward(Tuplestorestate *state);
#ifdef USE_ASSERT_CHECKING
static void check_read_pointer_rows(Tuplestorestate *state);
#else
#define check_read_pointer_rows(state)	((void) 0)
#endif
static void create_tempfile(Tuplestorestate *state);
static void tuplestore_updatemax(Tuplestorestate *state);
static unsigned int getlen(Tuplestorestate *state, bool forward);
static void *copytup_heap(Tuplestorestate *state, void *tup);
static void writetup_heap(Tuplestorestate *state, void *tup);
static int64 tuple_file_size(void *tup, bool backward);
static int64 dump_file_size(Tuplestorestate *state, void *tuple);
static void *readtup_heap(Tuplestorestate *state, unsigned int len,
						  bool forward);


/*
 *		tuplestore_begin_xxx
 *
 * Initialize for a tuple store operation.
 */
static Tuplestorestate *
tuplestore_begin_common(int eflags, bool interXact, int maxKBytes)
{
	Tuplestorestate *state;

	state = palloc0_object(Tuplestorestate);

	state->status = TSS_INMEM;
	state->eflags = eflags;
	state->interXact = interXact;
	state->putstart_file = -1;
	state->usedDisk = false;
	state->maxSpace = 0;
	state->allowedMem = maxKBytes * (int64) 1024;
	state->availMem = state->allowedMem;
	state->myfile = NULL;

	/*
	 * The palloc/pfree pattern for tuple memory is in a FIFO pattern.  A
	 * generation context is perfectly suited for this.
	 */
	state->context = GenerationContextCreate(CurrentMemoryContext,
											 "tuplestore tuples",
											 ALLOCSET_DEFAULT_SIZES);
	state->resowner = CurrentResourceOwner;

	state->memtupdeleted = 0;
	state->memtupcount = 0;
	state->rowstrimmed = 0;
	state->tuples = 0;

	state->memtupsize = TUPLESTORE_INITIAL_MEMTUPSIZE;

	state->growmemtuples = true;
	state->memtuples = palloc_array(void *, state->memtupsize);

	USEMEM(state, GetMemoryChunkSpace(state->memtuples));

	state->heldtuple = NULL;

	state->activeptr = 0;
	state->readptrcount = 1;
	state->readptrsize = 8;		/* arbitrary */
	state->readptrs = palloc_array(TSReadPointer, state->readptrsize);

	state->readptrs[0].eflags = eflags;
	state->readptrs[0].eof_reached = false;
	state->readptrs[0].row = 0;
	state->readptrs[0].current = 0;
	state->readptrs[0].heldblk = -1;
	state->readptrs[0].backlenpos.file = -1;
	state->writeblk = -1;

	return state;
}

/*
 * tuplestore_begin_heap
 *
 * Create a new tuplestore; other types of tuple stores (other than
 * "heap" tuple stores, for heap tuples) are possible, but not presently
 * implemented.
 *
 * randomAccess: if true, both forward and backward accesses to the
 * tuple store are allowed.
 *
 * interXact: if true, the files used for on-disk storage persist beyond the
 * end of the current transaction.  NOTE: It's the caller's responsibility to
 * create such a tuplestore in a memory context and resource owner that will
 * also survive transaction boundaries, and to ensure the tuplestore is closed
 * when it's no longer wanted.
 *
 * maxKBytes: how much data to store in memory (any data beyond this
 * amount is paged to disk).  When in doubt, use work_mem.
 */
Tuplestorestate *
tuplestore_begin_heap(bool randomAccess, bool interXact, int maxKBytes)
{
	Tuplestorestate *state;
	int			eflags;

	/*
	 * This interpretation of the meaning of randomAccess is compatible with
	 * the pre-8.3 behavior of tuplestores.
	 */
	eflags = randomAccess ?
		(EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND) :
		(EXEC_FLAG_REWIND);

	state = tuplestore_begin_common(eflags, interXact, maxKBytes);

	state->copytup = copytup_heap;
	state->writetup = writetup_heap;
	state->readtup = readtup_heap;

	return state;
}

/*
 * tuplestore_set_eflags
 *
 * Set the capability flags for read pointer 0 at a finer grain than is
 * allowed by tuplestore_begin_xxx.  This must be called before inserting
 * any data into the tuplestore.
 *
 * eflags is a bitmask following the meanings used for executor node
 * startup flags (see executor.h).  tuplestore pays attention to these bits:
 *		EXEC_FLAG_REWIND		need rewind to start
 *		EXEC_FLAG_BACKWARD		need backward fetch
 * If tuplestore_set_eflags is not called, REWIND is allowed, and BACKWARD
 * is set per "randomAccess" in the tuplestore_begin_xxx call.
 *
 * NOTE: setting BACKWARD without REWIND means the pointer can read backwards,
 * but not further than the truncation point (the furthest-back read pointer
 * position at the time of the last tuplestore_trim call).
 */
void
tuplestore_set_eflags(Tuplestorestate *state, int eflags)
{
	int			i;

	if (state->status != TSS_INMEM || state->tuples != 0)
		elog(ERROR, "too late to call tuplestore_set_eflags");

	state->readptrs[0].eflags = eflags;
	for (i = 1; i < state->readptrcount; i++)
		eflags |= state->readptrs[i].eflags;
	state->eflags = eflags;
}

/*
 * tuplestore_alloc_read_pointer - allocate another read pointer.
 *
 * Returns the pointer's index.
 *
 * The new pointer initially copies the position of read pointer 0.
 * It can have its own eflags, but if any data has been inserted into
 * the tuplestore, these eflags must not represent an increase in
 * requirements.
 */
int
tuplestore_alloc_read_pointer(Tuplestorestate *state, int eflags)
{
	/* Check for possible increase of requirements */
	if (state->status != TSS_INMEM || state->tuples != 0)
	{
		if ((state->eflags | eflags) != state->eflags)
			elog(ERROR, "too late to require new tuplestore eflags");
	}

	/* Make room for another read pointer if needed */
	if (state->readptrcount >= state->readptrsize)
	{
		int			newcnt = state->readptrsize * 2;

		state->readptrs = repalloc_array(state->readptrs, TSReadPointer, newcnt);
		state->readptrsize = newcnt;
	}

	/* And set it up */
	state->readptrs[state->readptrcount] = state->readptrs[0];
	state->readptrs[state->readptrcount].eflags = eflags;

	/*
	 * In READFILE state the active read pointer's position is the temp file's
	 * seek point, not what is in its variables.  So if we copied the active
	 * pointer, we must update the new pointer's position with a tell().
	 */
	if (state->status == TSS_READFILE &&
		state->activeptr == 0 &&
		!state->readptrs[0].eof_reached)
		BufFileTell(state->myfile,
					&state->readptrs[state->readptrcount].file,
					&state->readptrs[state->readptrcount].offset);

	state->eflags |= eflags;

	state->readptrcount++;
	state->readptrs[state->readptrcount - 1].heldblk = -1;
	if (state->status != TSS_INMEM)
		hold_block(state, state->readptrcount - 1,
				   state->status != TSS_READFILE || state->activeptr != 0 ?
				   state->readptrs[0].heldblk :
				   state->readptrs[0].eof_reached ? -1 :
				   BufFileTellBlock(state->myfile));

	return state->readptrcount - 1;
}

/*
 * tuplestore_clear
 *
 *	Delete all the contents of a tuplestore, reset its read pointers
 *	to the start, and reset absolute row numbers to start at zero.
 */
void
tuplestore_clear(Tuplestorestate *state)
{
	int			i;
	TSReadPointer *readptr;
	void	  **newtuples = NULL;

	/* 메모리로 돌아갈 때 쓸 memtuples 배열, 실패할 수 있으므로 먼저 만든다 */
	if (state->memtuples == NULL)
		newtuples = MemoryContextAlloc(state->context->parent,
									   TUPLESTORE_INITIAL_MEMTUPSIZE *
									   sizeof(void *));

	/* update the maxSpace before doing any USEMEM/FREEMEM adjustments */
	tuplestore_updatemax(state);

	if (state->myfile)
		BufFileClose(state->myfile);
	state->myfile = NULL;
	end_posindex(state);
	forget_held_blocks(state);
	state->putstart_file = -1;

#ifdef USE_ASSERT_CHECKING
	{
		int64		availMem = state->availMem;

		/*
		 * Below, we reset the memory context for storing tuples.  To save
		 * from having to always call GetMemoryChunkSpace() on all stored
		 * tuples, we adjust the availMem to forget all the tuples and just
		 * recall USEMEM for the space used by the memtuples array.  Here we
		 * just Assert that's correct and the memory tracking hasn't gone
		 * wrong anywhere.
		 */
		for (i = state->memtupdeleted; i < state->memtupcount; i++)
			availMem += GetMemoryChunkSpace(state->memtuples[i]);
		if (state->heldtuple)
			availMem += GetMemoryChunkSpace(state->heldtuple);
		if (state->puttuple)
			availMem += GetMemoryChunkSpace(state->puttuple);

		if (state->memtuples)
			availMem += GetMemoryChunkSpace(state->memtuples);

		Assert(availMem == state->allowedMem);
	}
#endif

	/* clear the memory consumed by the memory tuples */
	MemoryContextReset(state->context);
	state->puttuple = NULL;

	if (newtuples)
	{
		state->memtupsize = TUPLESTORE_INITIAL_MEMTUPSIZE;
		state->growmemtuples = true;
		state->memtuples = newtuples;
	}

	/*
	 * Zero the used memory and re-consume the space for the memtuples array.
	 * This saves having to FREEMEM for each stored tuple.
	 */
	state->availMem = state->allowedMem;
	USEMEM(state, GetMemoryChunkSpace(state->memtuples));

	state->status = TSS_INMEM;
	state->memtupdeleted = 0;
	state->memtupcount = 0;
	state->rowstrimmed = 0;
	state->tuples = 0;
	state->heldtuple = NULL;
	readptr = state->readptrs;
	for (i = 0; i < state->readptrcount; readptr++, i++)
	{
		readptr->eof_reached = false;
		readptr->row = 0;
		readptr->current = 0;
	}
}

/*
 * tuplestore_end
 *
 *	Release resources and clean up.
 */
void
tuplestore_end(Tuplestorestate *state)
{
	if (state->myfile)
		BufFileClose(state->myfile);
	end_posindex(state);

	MemoryContextDelete(state->context);
	if (state->memtuples)
		pfree(state->memtuples);
	pfree(state->readptrs);
	pfree(state);
}

/*
 * tuplestore_select_read_pointer - make the specified read pointer active
 */
void
tuplestore_select_read_pointer(Tuplestorestate *state, int ptr)
{
	TSReadPointer *readptr;
	TSReadPointer *oldptr;

	Assert(ptr >= 0 && ptr < state->readptrcount);

	check_read_pointer_rows(state);

	/* No work if already active */
	if (ptr == state->activeptr)
		return;

	readptr = &state->readptrs[ptr];
	oldptr = &state->readptrs[state->activeptr];

	switch (state->status)
	{
		case TSS_INMEM:
		case TSS_WRITEFILE:
			/* no work */
			break;
		case TSS_READFILE:

			/*
			 * First, save the current read position in the pointer about to
			 * become inactive.
			 */
			if (!oldptr->eof_reached)
				BufFileTell(state->myfile,
							&oldptr->file,
							&oldptr->offset);
			hold_block(state, state->activeptr, oldptr->eof_reached ? -1 :
					   BufFileTellBlock(state->myfile));

			/*
			 * We have to make the temp file's seek position equal to the
			 * logical position of the new read pointer.  In eof_reached
			 * state, that's the EOF, which we have available from the saved
			 * write position.
			 */
			if (readptr->eof_reached)
			{
				if (BufFileSeek(state->myfile,
								state->writepos_file,
								state->writepos_offset,
								SEEK_SET) != 0)
					ereport(ERROR,
							(errcode_for_file_access(),
							 errmsg("could not seek in tuplestore temporary file")));
			}
			else
			{
				if (BufFileSeek(state->myfile,
								readptr->file,
								readptr->offset,
								SEEK_SET) != 0)
					ereport(ERROR,
							(errcode_for_file_access(),
							 errmsg("could not seek in tuplestore temporary file")));
			}
			break;
		default:
			elog(ERROR, "invalid tuplestore state");
			break;
	}

	state->activeptr = ptr;
}

/*
 * tuplestore_tuple_count
 *
 * Returns the number of tuples added since creation or the last
 * tuplestore_clear().
 */
int64
tuplestore_tuple_count(Tuplestorestate *state)
{
	return state->tuples;
}

/*
 * tuplestore_ateof
 *
 * Returns the active read pointer's eof_reached state.
 */
bool
tuplestore_ateof(Tuplestorestate *state)
{
	return state->readptrs[state->activeptr].eof_reached;
}

/*
 * Grow the memtuples[] array, if possible within our memory constraint.  We
 * must not exceed INT_MAX tuples in memory or the caller-provided memory
 * limit.  Return true if we were able to enlarge the array, false if not.
 *
 * Normally, at each increment we double the size of the array.  When doing
 * that would exceed a limit, we attempt one last, smaller increase (and then
 * clear the growmemtuples flag so we don't try any more).  That allows us to
 * use memory as fully as permitted; sticking to the pure doubling rule could
 * result in almost half going unused.  Because availMem moves around with
 * tuple addition/removal, we need some rule to prevent making repeated small
 * increases in memtupsize, which would just be useless thrashing.  The
 * growmemtuples flag accomplishes that and also prevents useless
 * recalculations in this function.
 */
static bool
grow_memtuples(Tuplestorestate *state)
{
	int			newmemtupsize;
	int			memtupsize = state->memtupsize;
	int64		memNowUsed = state->allowedMem - state->availMem;
	Size		oldspace;

	/* Forget it if we've already maxed out memtuples, per comment above */
	if (!state->growmemtuples)
		return false;

	/* Select new value of memtupsize */
	if (memNowUsed <= state->availMem)
	{
		/*
		 * We've used no more than half of allowedMem; double our usage,
		 * clamping at INT_MAX tuples.
		 */
		if (memtupsize < INT_MAX / 2)
			newmemtupsize = memtupsize * 2;
		else
		{
			newmemtupsize = INT_MAX;
			state->growmemtuples = false;
		}
	}
	else
	{
		/*
		 * This will be the last increment of memtupsize.  Abandon doubling
		 * strategy and instead increase as much as we safely can.
		 *
		 * To stay within allowedMem, we can't increase memtupsize by more
		 * than availMem / sizeof(void *) elements. In practice, we want to
		 * increase it by considerably less, because we need to leave some
		 * space for the tuples to which the new array slots will refer.  We
		 * assume the new tuples will be about the same size as the tuples
		 * we've already seen, and thus we can extrapolate from the space
		 * consumption so far to estimate an appropriate new size for the
		 * memtuples array.  The optimal value might be higher or lower than
		 * this estimate, but it's hard to know that in advance.  We again
		 * clamp at INT_MAX tuples.
		 *
		 * This calculation is safe against enlarging the array so much that
		 * LACKMEM becomes true, because the memory currently used includes
		 * the present array; thus, there would be enough allowedMem for the
		 * new array elements even if no other memory were currently used.
		 *
		 * We do the arithmetic in float8, because otherwise the product of
		 * memtupsize and allowedMem could overflow.  Any inaccuracy in the
		 * result should be insignificant; but even if we computed a
		 * completely insane result, the checks below will prevent anything
		 * really bad from happening.
		 */
		double		grow_ratio;

		grow_ratio = (double) state->allowedMem / (double) memNowUsed;
		if (memtupsize * grow_ratio < INT_MAX)
			newmemtupsize = (int) (memtupsize * grow_ratio);
		else
			newmemtupsize = INT_MAX;

		/* We won't make any further enlargement attempts */
		state->growmemtuples = false;
	}

	/* Must enlarge array by at least one element, else report failure */
	if (newmemtupsize <= memtupsize)
		goto noalloc;

	/*
	 * On a 32-bit machine, allowedMem could exceed MaxAllocHugeSize.  Clamp
	 * to ensure our request won't be rejected.  Note that we can easily
	 * exhaust address space before facing this outcome.  (This is presently
	 * impossible due to guc.c's MAX_KILOBYTES limitation on work_mem, but
	 * don't rely on that at this distance.)
	 */
	if ((Size) newmemtupsize >= MaxAllocHugeSize / sizeof(void *))
	{
		newmemtupsize = (int) (MaxAllocHugeSize / sizeof(void *));
		state->growmemtuples = false;	/* can't grow any more */
	}

	/*
	 * We need to be sure that we do not cause LACKMEM to become true, else
	 * the space management algorithm will go nuts.  The code above should
	 * never generate a dangerous request, but to be safe, check explicitly
	 * that the array growth fits within availMem.  (We could still cause
	 * LACKMEM if the memory chunk overhead associated with the memtuples
	 * array were to increase.  That shouldn't happen because we chose the
	 * initial array size large enough to ensure that palloc will be treating
	 * both old and new arrays as separate chunks.  But we'll check LACKMEM
	 * explicitly below just in case.)
	 */
	if (state->availMem < (int64) ((newmemtupsize - memtupsize) * sizeof(void *)))
		goto noalloc;

	/* 이제 늘린다.  repalloc이 성공한 뒤에만 회계를 갱신한다 */
	oldspace = GetMemoryChunkSpace(state->memtuples);
	state->memtuples = (void **)
		repalloc_huge(state->memtuples,
					  newmemtupsize * sizeof(void *));
	state->memtupsize = newmemtupsize;
	FREEMEM(state, oldspace);
	USEMEM(state, GetMemoryChunkSpace(state->memtuples));
	if (LACKMEM(state))
		elog(ERROR, "unexpected out-of-memory situation in tuplestore");
	return true;

noalloc:
	/* If for any reason we didn't realloc, shut off future attempts */
	state->growmemtuples = false;
	return false;
}

/*
 * Accept one tuple and append it to the tuplestore.
 *
 * Note that the input tuple is always copied; the caller need not save it.
 *
 * If the active read pointer is currently "at EOF", it remains so (the read
 * pointer implicitly advances along with the write pointer); otherwise the
 * read pointer is unchanged.  Non-active read pointers do not move, which
 * means they are certain to not be "at EOF" immediately after puttuple.
 * This curious-seeming behavior is for the convenience of nodeMaterial.c and
 * nodeCtescan.c, which would otherwise need to do extra pointer repositioning
 * steps.
 *
 * tuplestore_puttupleslot() is a convenience routine to collect data from
 * a TupleTableSlot without an extra copy operation.
 */
void
tuplestore_puttupleslot(Tuplestorestate *state,
						TupleTableSlot *slot)
{
	MinimalTuple tuple;
	MemoryContext oldcxt;

	/* 실패한 put을 먼저 되돌려, 거기서 오류가 나도 새 튜플이 새지 않게 한다 */
	if (unlikely(PUT_FAILED(state)))
		undo_failed_put(state);

	oldcxt = MemoryContextSwitchTo(state->context);

	/*
	 * Form a MinimalTuple in working memory
	 */
	tuple = ExecCopySlotMinimalTuple(slot);
	USEMEM(state, GetMemoryChunkSpace(tuple));

	tuplestore_puttuple_common(state, tuple);

	MemoryContextSwitchTo(oldcxt);
}

/*
 * "Standard" case to copy from a HeapTuple.  This is actually now somewhat
 * deprecated, but not worth getting rid of in view of the number of callers.
 */
void
tuplestore_puttuple(Tuplestorestate *state, HeapTuple tuple)
{
	MemoryContext oldcxt;

	if (unlikely(PUT_FAILED(state)))
		undo_failed_put(state);

	oldcxt = MemoryContextSwitchTo(state->context);

	/*
	 * Copy the tuple.  (Must do this even in WRITEFILE case.  Note that
	 * COPYTUP includes USEMEM, so we needn't do that here.)
	 */
	tuple = COPYTUP(state, tuple);

	tuplestore_puttuple_common(state, tuple);

	MemoryContextSwitchTo(oldcxt);
}

/*
 * Similar to tuplestore_puttuple(), but work from values + nulls arrays.
 * This avoids an extra tuple-construction operation.
 */
void
tuplestore_putvalues(Tuplestorestate *state, TupleDesc tdesc,
					 const Datum *values, const bool *isnull)
{
	MinimalTuple tuple;
	MemoryContext oldcxt;

	if (unlikely(PUT_FAILED(state)))
		undo_failed_put(state);

	oldcxt = MemoryContextSwitchTo(state->context);

	tuple = heap_form_minimal_tuple(tdesc, values, isnull, 0);
	USEMEM(state, GetMemoryChunkSpace(tuple));

	tuplestore_puttuple_common(state, tuple);

	MemoryContextSwitchTo(oldcxt);
}

static void
tuplestore_puttuple_common(Tuplestorestate *state, void *tuple)
{
	TSReadPointer *readptr;
	int			i;
	TSFilePos	start;
	int64		startblk;

	check_read_pointer_rows(state);

	switch (state->status)
	{
		case TSS_INMEM:

			/*
			 * 필요에 따라 배열을 키운다.  빈 슬롯이 하나 남아 있는 동안
			 * 시도한다; 그것이 실패하면 튜플은 stash되지 않고 테이프 기반
			 * 동작으로 전환한다.
			 */
			if (state->memtupcount >= state->memtupsize - 1)
			{
				state->puttuple = tuple;
				(void) grow_memtuples(state);
				state->puttuple = NULL;
				Assert(state->memtupcount < state->memtupsize);
			}

			/* 배열 슬롯과 메모리에 여유가 남으면 튜플을 stash한다 */
			if (state->memtupcount + 1 < state->memtupsize && !LACKMEM(state))
			{
				state->memtuples[state->memtupcount++] = tuple;
				state->tuples++;

				/* 필요에 따라 읽기 포인터를 갱신한다; 위의 API 명세 참조 */
				readptr = state->readptrs;
				for (i = 0; i < state->readptrcount; readptr++, i++)
				{
					if (readptr->eof_reached && i != state->activeptr)
					{
						readptr->eof_reached = false;
						readptr->row = state->tuples - 1;
						readptr->current = state->memtupcount - 1;
					}
				}
				return;
			}

			/*
			 * 아니다. 테이프 기반 동작으로 전환할 때다.  파일을 먼저 만들어,
			 * 거기서 실패해도 저장소가 원래대로 남게 한다.
			 */
			if (state->myfile == NULL)
			{
				state->puttuple = tuple;
				create_tempfile(state);
				state->puttuple = NULL;
			}

			/*
			 * 덤프하기 전에 덤프 전체와 튜플을 temp_file_limit과 대조한다.
			 * 그래야 한도를 넘어도 튜플만 거부되고 저장소는 메모리에 남는다.
			 * 이 계산에는 버퍼에 남을 바이트도 넣는다.
			 */
			if (temp_file_limit >= 0 &&
				TempFileLimitExceeded(dump_file_size(state, tuple)))
			{
				FREEMEM(state, GetMemoryChunkSpace(tuple));
				heap_free_minimal_tuple(tuple);
				ereport(ERROR,
						(errcode(ERRCODE_CONFIGURATION_LIMIT_EXCEEDED),
						 errmsg("temporary file size exceeds \"temp_file_limit\" (%dkB)",
								temp_file_limit)));
			}

			/*
			 * Freeze the decision about whether trailing length words will be
			 * used.  We can't change this choice once data is on tape, even
			 * though callers might drop the requirement.
			 */
			state->backward = (state->eflags & EXEC_FLAG_BACKWARD) != 0;
			forget_held_blocks(state);

			/*
			 * Update the maximum space used before dumping the tuples.  It's
			 * possible that more space will be used by the tuples in memory
			 * than the space that will be used on disk.
			 */
			tuplestore_updatemax(state);

			/*
			 * 튜플은 덤프 뒤에야 쓴다.  그래야 undo_failed_put()이 실패한
			 * 덤프를 그 튜플 없이 마칠 수 있다.
			 */
			state->puttuple = tuple;
			begin_posindex(state);
			state->status = TSS_WRITEFILE;
			dumptuples(state);
			state->puttuple = NULL;

			/* 이제 튜플을 파일 상태에서처럼 쓴다 */
			tuplestore_puttuple_common(state, tuple);
			return;

		case TSS_READFILE:

			/*
			 * Switch from reading to writing.
			 */
			if (!state->readptrs[state->activeptr].eof_reached)
				BufFileTell(state->myfile,
							&state->readptrs[state->activeptr].file,
							&state->readptrs[state->activeptr].offset);
			hold_block(state, state->activeptr,
					   state->readptrs[state->activeptr].eof_reached ? -1 :
					   BufFileTellBlock(state->myfile));
			if (BufFileSeek(state->myfile,
							state->writepos_file, state->writepos_offset,
							SEEK_SET) != 0)
				ereport(ERROR,
						(errcode_for_file_access(),
						 errmsg("could not seek in tuplestore temporary file")));
			state->status = TSS_WRITEFILE;
			pg_fallthrough;

		case TSS_WRITEFILE:

			/* put 함수들이 이번 것 이전의 실패한 put을 모두 되돌렸다 */
			Assert(!PUT_FAILED(state));

			/*
			 * 튜플을 먼저 쓰고, 모두 쓰일 때까지 다른 것은 아무것도 바꾸지
			 * 않는다.  그래야 실패한 쓰기를 파일을 시작 위치로 잘라내서 되돌릴
			 * 수 있다.
			 */
			start = tell_tuple_pos(state);
			startblk = BufFileTellBlock(state->myfile);
			follow_block(state, -1, startblk);
			state->putstart_file = start.file;
			state->putstart_offset = start.offset;
			state->puttuple = tuple;
			WRITETUP(state, tuple);
			state->puttuple = NULL;

			if (TUPPOS_WANTED(state, state->tuples))
				note_tuple_pos(state, state->tuples, start);

			/* 필요에 따라 읽기 포인터를 갱신한다. 위의 API 명세를 참조하라 */
			readptr = state->readptrs;
			for (i = 0; i < state->readptrcount; readptr++, i++)
			{
				if (readptr->eof_reached && i != state->activeptr)
				{
					readptr->eof_reached = false;
					readptr->row = state->tuples;
					readptr->file = start.file;
					readptr->offset = start.offset;
					hold_block(state, i, startblk);
				}
			}

			state->tuples++;
			state->putstart_file = -1;
			break;
		default:
			elog(ERROR, "invalid tuplestore state");
			break;
	}
}

/*
 * Fetch the next tuple in either forward or back direction.
 * Returns NULL if no more tuples.  If should_free is set, the
 * caller must pfree the returned tuple when done with it.
 *
 * Backward scan is only allowed if the active read pointer has
 * EXEC_FLAG_BACKWARD, as set via randomAccess, tuplestore_set_eflags()
 * or tuplestore_alloc_read_pointer().
 */
static void *
tuplestore_gettuple(Tuplestorestate *state, bool forward,
					bool *should_free)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];
	unsigned int tuplen;
	void	   *tup;

	Assert(forward || (readptr->eflags & EXEC_FLAG_BACKWARD));

	check_read_pointer_rows(state);

	switch (state->status)
	{
		case TSS_INMEM:
			*should_free = false;
			if (forward)
			{
				if (readptr->eof_reached)
					return NULL;
				if (readptr->current < state->memtupcount)
				{
					/* We have another tuple, so return it */
					readptr->row++;
					return state->memtuples[readptr->current++];
				}
				readptr->eof_reached = true;
				return NULL;
			}
			else
			{
				/*
				 * if all tuples are fetched already then we return last
				 * tuple, else tuple before last returned.
				 */
				if (readptr->eof_reached)
				{
					readptr->row = state->tuples;
					readptr->current = state->memtupcount;
					readptr->eof_reached = false;
				}
				else
				{
					if (readptr->current <= state->memtupdeleted)
					{
						Assert(state->rowstrimmed == 0);
						return NULL;
					}
					readptr->row--; /* last returned tuple */
					readptr->current--;
				}
				if (readptr->current <= state->memtupdeleted)
				{
					Assert(state->rowstrimmed == 0);
					return NULL;
				}
				return state->memtuples[readptr->current - 1];
			}
			break;

		case TSS_WRITEFILE:
			/* Skip state change if we'll just return NULL */
			if (readptr->eof_reached && forward)
				return NULL;
			switch_to_readfile(state);
			pg_fallthrough;

		case TSS_READFILE:
			*should_free = true;
			if (forward)
			{
				if ((tuplen = getlen(state, true)) != 0)
				{
					tup = READTUP(state, tuplen, true);
					/* 여기서의 역방향 가져오기는 이 길이로 시작한다 */
					if (state->backward)
					{
						readptr->backlenpos = tell_tuple_pos(state);
						readptr->backlen = tuplen;
					}
					readptr->row++;
					follow_block(state, state->activeptr,
								 BufFileTellBlock(state->myfile));
					return tup;
				}
				else
				{
					readptr->eof_reached = true;
					return NULL;
				}
			}

			/*
			 * 역방향.
			 *
			 * 모든 튜플을 이미 가져왔으면 마지막 튜플을 반환하고, 그렇지 않으면
			 * 마지막으로 반환한 튜플의 앞 튜플을 반환하며, 마지막으로 반환한
			 * 튜플은 뒤로 건너뛴다.
			 */
			if (readptr->eof_reached)
			{
				readptr->eof_reached = false;
				readptr->row = state->tuples;
			}
			else if (step_record_backward(state))
				readptr->row--;

			/*
			 * 이제 반환할 튜플이 있다면 그 바로 뒤에 있다.  파일 시작에서는
			 * 뒤로 건너뛴 튜플이 정방향으로 다음에 읽을 튜플로 남는다(명백히
			 * 옳지는 않지만, 메모리 내 케이스가 그렇게 동작한다).
			 */
			if ((tuplen = getlen(state, false)) == 0)
			{
				readptr->row = state->rowstrimmed;
				Assert(state->rowstrimmed == 0);
				return NULL;
			}
			tup = READTUP(state, tuplen, false);
			follow_block(state, state->activeptr,
						 BufFileTellBlock(state->myfile));
			return tup;

		default:
			elog(ERROR, "invalid tuplestore state");
			return NULL;		/* keep compiler quiet */
	}
}

/*
 * tuplestore_gettupleslot - exported function to fetch a MinimalTuple
 *
 * If successful, put tuple in slot and return true; else, clear the slot
 * and return false.
 *
 * If copy is true, the slot receives a copied tuple (allocated in current
 * memory context) that will stay valid regardless of future manipulations of
 * the tuplestore's state.  If copy is false, the slot may just receive a
 * pointer to a tuple held within the tuplestore.  The latter is more
 * efficient but the slot contents may be corrupted if additional writes to
 * the tuplestore occur.  (If using tuplestore_trim, see comments therein.)
 */
bool
tuplestore_gettupleslot(Tuplestorestate *state, bool forward,
						bool copy, TupleTableSlot *slot)
{
	MinimalTuple tuple;
	bool		should_free;

	tuple = (MinimalTuple) tuplestore_gettuple(state, forward, &should_free);

	if (tuple)
	{
		if (copy && !should_free)
		{
			tuple = heap_copy_minimal_tuple(tuple, 0);
			should_free = true;
		}
		ExecStoreMinimalTuple(tuple, slot, should_free);
		return true;
	}
	else
	{
		ExecClearTuple(slot);
		return false;
	}
}

/*
 * tuplestore_gettupleslot_force - exported function to fetch a tuple
 *
 * This is identical to tuplestore_gettupleslot except the given slot can be
 * any kind of slot; it need not be one that will accept a MinimalTuple.
 */
bool
tuplestore_gettupleslot_force(Tuplestorestate *state, bool forward,
							  bool copy, TupleTableSlot *slot)
{
	MinimalTuple tuple;
	bool		should_free;

	tuple = (MinimalTuple) tuplestore_gettuple(state, forward, &should_free);

	if (tuple)
	{
		if (copy && !should_free)
		{
			tuple = heap_copy_minimal_tuple(tuple, 0);
			should_free = true;
		}
		ExecForceStoreMinimalTuple(tuple, slot, should_free);
		return true;
	}
	else
	{
		ExecClearTuple(slot);
		return false;
	}
}

/*
 * tuplestore_advance - exported function to adjust position without fetching
 *
 * Returns true if able to advance over a tuple, false if not.
 */
bool
tuplestore_advance(Tuplestorestate *state, bool forward)
{
	return tuplestore_skiptuples(state, 1, forward);
}

/*
 * Advance over N tuples in either forward or back direction,
 * without returning any data.  N<=0 is a no-op.
 * Returns true if successful, false if ran out of tuples.
 */
bool
tuplestore_skiptuples(Tuplestorestate *state, int64 ntuples, bool forward)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];
	int64		limit;

	Assert(forward || (readptr->eflags & EXEC_FLAG_BACKWARD));

	if (ntuples <= 0)
		return true;

	if (forward)
	{
		if (readptr->eof_reached)
			return false;
		/* limit is the distance to EOF; reaching EOF means running out */
		limit = (state->tuples + 1) - readptr->row;
		if (!tuplestore_seek(state, readptr->row + Min(limit, ntuples)))
			return false;
		return (ntuples < limit);
	}
	else
	{
		if (readptr->eof_reached)
		{
			/* The first step goes from EOF onto the last tuple */
			(void) tuplestore_seek(state, state->tuples);
			ntuples--;
		}
		/* limit is the distance to the start; reaching it means running out */
		limit = readptr->row - state->rowstrimmed;
		if (!tuplestore_seek(state, readptr->row - Min(limit, ntuples)))
			return false;
		return (ntuples < limit);
	}
}

/*
 * tuplestore_tell - return the active read pointer's absolute row number
 *
 * If the read pointer is "at EOF" then the result is state->tuples + 1;
 * otherwise it is in the range 0..state->tuples.
 */
int64
tuplestore_tell(Tuplestorestate *state)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];

	return readptr->eof_reached ? (state->tuples + 1) : readptr->row;
}

/*
 * tuplestore_seek - move the active read pointer to an absolute row number
 *
 * The argument is interpreted as per tuplestore_tell(); in particular,
 * row = state->tuples + 1 causes the pointer to be set "at EOF", while
 * row = state->tuples causes the pointer to be set after the last stored
 * row but not "at EOF".
 *
 * Returns true if successful, false if the argument is out of range
 * (including pointing to a trimmed-away tuple); the tuplestore state
 * is unchanged in the latter case.
 *
 * Moving backward requires EXEC_FLAG_BACKWARD.
 */
bool
tuplestore_seek(Tuplestorestate *state, int64 row)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];
	int64		cur;

	check_read_pointer_rows(state);

	/* Quick exit if row is obviously bogus */
	if (row < state->rowstrimmed || row > state->tuples + 1)
		return false;
	/* Quick exit for no-op requests */
	cur = tuplestore_tell(state);
	if (row == cur)
		return true;
	Assert(row > cur || (readptr->eflags & EXEC_FLAG_BACKWARD));

	switch (state->status)
	{
		case TSS_INMEM:
			if (row > state->tuples)
				readptr->eof_reached = true;
			else
			{
				/* base is the absolute row number of memtuples[0] */
				int64		base = state->tuples - state->memtupcount;

				readptr->eof_reached = false;
				readptr->row = row;
				readptr->current = (int) (row - base);
			}
			return true;

		case TSS_WRITEFILE:
			switch_to_readfile(state);
			pg_fallthrough;

		case TSS_READFILE:
			/* We must seek the file to the correct tuple */
			if (readptr->eof_reached)
			{
				/* Return to the state of being just past the last tuple */
				readptr->eof_reached = false;
				readptr->row = state->tuples;
			}

			/* 스텝이 줄어들면 알려진 위치로 점프한 다음 차례로 이동한다 */
			seek_nearest_known(state, row);

			while (readptr->row < row)
			{
				/* This should fail only when we're advancing to "at EOF" */
				if (!step_record_forward(state))
				{
					Assert(readptr->row == state->tuples);
					readptr->eof_reached = true;
					follow_block(state, state->activeptr,
								 BufFileTellBlock(state->myfile));
					return true;
				}
				readptr->row++;
				CHECK_FOR_INTERRUPTS();
			}
			while (readptr->row > row)
			{
				/* This should not fail given prior test against rowstrimmed */
				if (!step_record_backward(state))
					ereport(ERROR,
							(errcode_for_file_access(),
							 errmsg("could not seek in tuplestore temporary file")));
				readptr->row--;
				CHECK_FOR_INTERRUPTS();
			}
			follow_block(state, state->activeptr,
						 BufFileTellBlock(state->myfile));
			return true;

		default:
			elog(ERROR, "invalid tuplestore state");
			return false;		/* keep compiler quiet */
	}
}

/*
 * dumptuples - 메모리에서 튜플을 제거하고 테이프에 쓴다
 *
 * 부수 효과로, 각 읽기 포인터의 위치를 "current" 형식에서 파일/오프셋 형식으로
 * 변환해야 한다.  단 eof_reached 포인터는 상태를 바꿀 필요가 없다.  또한
 * posindex가 유지하는 행들의 파일 위치를 기록한다.
 */
static void
dumptuples(Tuplestorestate *state)
{
	/* memtuples[0]의 절대 행 번호, tuplestore_seek에서와 같다 */
	int64		base = state->tuples - state->memtupcount;
	int			i;

	/* Writing to the file invalidates slots anyway, so drop any held tuple */
	release_heldtuple(state);

	for (i = state->memtupdeleted;; i++)
	{
		TSReadPointer *readptr = state->readptrs;
		TSFilePos	pos;
		int64		blk = BufFileTellBlock(state->myfile);
		bool		here = false;
		int			j;

		for (j = 0; j < state->readptrcount; readptr++, j++)
		{
			if (i == readptr->current && !readptr->eof_reached)
			{
				BufFileTell(state->myfile,
							&readptr->file, &readptr->offset);
				here = true;
			}
		}
		follow_block(state, -1, blk);
		if (i >= state->memtupcount)
		{
			if (here)
				hold_pointers_at(state, i, blk);
			break;
		}

#if SIZEOF_VOID_P < 8

		/*
		 * 32비트 빌드에서는 색인이 자체 배열이라 덤프 중에 커진다.  행을 쓰기
		 * 전에 키워, 할당이 실패해도 항목 없이 쓰인 행이 남지 않게 한다.
		 */
		if (TUPPOS_WANTED(state, base + i) &&
			((base + i - state->rowstrimmed) >> state->posshift) >=
			state->posindexsize)
			grow_posindex(state);
#endif

		/* 실패한 쓰기는 행이 시작되는 곳까지 잘라낸다 */
		pos = tell_tuple_pos(state);
		state->putstart_file = pos.file;
		state->putstart_offset = pos.offset;
		WRITETUP(state, state->memtuples[i]);
		state->putstart_file = -1;

		/* 이제 블록이 버퍼에 들 수 있으므로 이 행의 포인터들이 점유한다 */
		if (here)
			hold_pointers_at(state, i, blk);

		/*
		 * 방금 그 튜플을 삭제했다는 사실을 추적하도록 memtupdeleted를
		 * 증가시킨다.  아래에서 memtupdeleted를 0으로 되돌린다는 이유로 이것을
		 * 없애서는 안 된다.  나중의 WRITETUP이 (예: 디스크 공간 부족으로)
		 * 실패하면 그 지점에 도달하지 못할 수 있다.  그 경우 사실상 손상된
		 * tuplestore를 남긴 채 에러로 빠져나가게 되며, Portal의 holdStore 같은
		 * 영속 자료 구조라면 상당히 나쁜 일이다.
		 */
		state->memtupdeleted++;

		/* 항목이 이 슬롯을 차지할 수 있으므로 튜플을 해제한 뒤에 적는다 */
		if (TUPPOS_WANTED(state, base + i))
			note_tuple_pos(state, base + i, pos);
	}
	/* Now we can reset memtupdeleted along with memtupcount */
	state->memtupdeleted = 0;
	state->memtupcount = 0;

	/* 색인이 넘겨받지 않은 한 파일 상태에는 memtuples가 필요 없다 */
	if ((void *) state->posindex != (void *) state->memtuples)
	{
		FREEMEM(state, GetMemoryChunkSpace(state->memtuples));
		pfree(state->memtuples);
	}
	state->memtuples = NULL;
	state->memtupsize = 0;
}

/*
 * begin_posindex - dumptuples()를 위한 파일 위치 색인을 준비한다
 *
 * 64비트 빌드에서 색인은 memtuples 배열을 넘겨받는다.  항목은 슬롯 하나에
 * 들어가며 그 튜플이 해제된 뒤 그 행의 슬롯 또는 그 아래에 쓰이므로, 덤프가
 * 이 배열을 넘어 커지지도 튜플을 덮어쓰지도 않는다.  32비트 빌드는 덤프가
 * 시작되기 전에 여기서 작은 배열을 할당하므로, 그 할당이 실패해도 되돌릴
 * 것이 없다.
 */
static void
begin_posindex(Tuplestorestate *state)
{
	Assert(state->status == TSS_INMEM);
	Assert(state->posindex == NULL);

#if SIZEOF_VOID_P >= 8
	StaticAssertStmt(sizeof(TSFilePos) <= sizeof(void *),
					 "posindex entries must fit memtuples slots");
	state->posindex = (void *) state->memtuples;
	state->posindexsize = state->memtupsize;
#else
	/* 첫 행에는 항상 항목이 필요하므로 availMem과 대조하지 않는다 */
	state->posindex = MemoryContextAlloc(state->context->parent, 64);
	state->posindexsize = 64 / sizeof(TSFilePos);
	USEMEM(state, GetMemoryChunkSpace(state->posindex));
#endif
	state->posshift = 0;
}

/*
 * end_posindex - 파일 위치 색인을 해제한다
 *
 * 실패한 덤프는 색인이 memtuples 배열을 공유한 채로 남기며, 이 배열은
 * undo_failed_put()이 덤프를 마칠 때까지 memtuples가 소유한다.
 */
static void
end_posindex(Tuplestorestate *state)
{
	if (state->posindex &&
		(void *) state->posindex != (void *) state->memtuples)
	{
		FREEMEM(state, GetMemoryChunkSpace(state->posindex));
		pfree(state->posindex);
	}
	state->posindex = NULL;
	state->posindexsize = 0;
	state->posshift = 0;
}

/*
 * grow_posindex - 꽉 찬 파일 위치 색인에 공간을 만든다
 *
 * 배열을 두 배로 늘리거나 work_mem의 남은 부분을 가져와 키운다.  남은 것이
 * 없으면 항목을 하나 걸러 하나씩 남기고 간격을 두 배로 한다.
 */
static void
grow_posindex(Tuplestorestate *state)
{
	int64		newsize;

	Assert((void *) state->posindex != (void *) state->memtuples);

	/* repalloc은 차이만큼만 더한다. 청크 헤더를 위한 공간을 남긴다 */
	newsize = state->posindexsize +
		(state->availMem - POSINDEX_CHUNK_SLOP) / (int64) sizeof(TSFilePos);
	newsize = Min(newsize, 2 * (int64) state->posindexsize);
	newsize = Min(newsize, (int64) (MaxAllocSize / sizeof(TSFilePos)));

	if (newsize > state->posindexsize)
	{
		int64		oldspace = GetMemoryChunkSpace(state->posindex);

		state->posindex = repalloc_array(state->posindex, TSFilePos, newsize);
		FREEMEM(state, oldspace);
		USEMEM(state, GetMemoryChunkSpace(state->posindex));
		state->posindexsize = (int) newsize;
	}
	else
	{
		/* 올림을 해서, 개수가 홀수이면 마지막 항목을 남긴다 */
		for (int idx = 0; idx < (int) (((int64) state->posindexsize + 1) / 2); idx++)
			state->posindex[idx] = state->posindex[2 * idx];
		state->posshift++;
	}
}

/*
 * tell_tuple_pos - 다음 행이 시작될 파일 위치
 */
static TSFilePos
tell_tuple_pos(Tuplestorestate *state)
{
	TSFilePos	pos;
	int			file;
	pgoff_t		offset;

	BufFileTell(state->myfile, &file, &offset);
	if (offset < 0 || offset > PG_UINT32_MAX)
		elog(ERROR, "tuplestore temporary file offset %lld out of range",
			 (long long) offset);
	pos.file = file;
	pos.offset = (uint32) offset;
	return pos;
}

/*
 * note_tuple_pos - 행이 파일 위치 "pos"에서 시작함을 기록한다
 *
 * 호출자는 TUPPOS_WANTED를 먼저 검사한다.  조회는 state->tuples 위치 또는 그
 * 너머에 있는 행의 항목을 무시하므로, 행 덧붙이기에 실패해도 사용 중인 낡은
 * 항목이 남지 않는다.
 */
static void
note_tuple_pos(Tuplestorestate *state, int64 row, TSFilePos pos)
{
	int64		nrows = row - state->rowstrimmed;	/* 그 앞의 행들 */
	int64		idx;

	Assert(TUPPOS_WANTED(state, row));

	if ((nrows >> state->posshift) >= state->posindexsize)
	{
		grow_posindex(state);
		if (!TUPPOS_WANTED(state, row))
			return;
	}

	idx = nrows >> state->posshift;
	Assert(idx < state->posindexsize);
	state->posindex[idx] = pos;
}

/*
 * jump_steps - 알려진 행 "from"으로 점프해서 "target"에 도달하는 스텝 수
 *
 * 점프 한 번에 이동 스텝을 더한 값이고, "from"이 목표이면 0이다.  뒤로 차례로
 * 이동하려면 역방향 스캔을 위한 길이 워드가 필요하다.
 */
static inline int64
jump_steps(Tuplestorestate *state, int64 from, int64 target)
{
	if (from == target)
		return 0;
	if (from > target && !state->backward)
		return PG_INT64_MAX;
	return 1 + (from > target ? from - target : target - from);
}

/*
 * seek_nearest_known - 스텝이 줄어들면 활성 읽기 포인터를 "row" 근처의
 * 알려진 파일 위치로 점프시킨다. 나머지는 호출자가 차례로 이동한다
 *
 * 알려진 위치는 목표 양쪽의 색인 항목(끝은 쓰기 위치가 대신한다)과 다른 읽기
 * 포인터들이다.  그중 jump_steps가 가장 적은 것을 사용하되, 포인터가 있는
 * 곳에서 차례로 이동하는 것이 더 많이 들지 않으면 사용하지 않는다.  역방향
 * 이동은 스텝 비용이 더 크므로 동점이면 진다.
 */
static void
seek_nearest_known(Tuplestorestate *state, int64 row)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];
	int64		target = Min(row, state->tuples);	/* 호출자가 EOF까지 이동 */
	int64		prev;
	int64		next;
	int64		start;
	int64		steps;
	int64		cur;
	int			anchor = -1;
	int			file;
	pgoff_t		offset;

	/* target 위치 또는 그 앞의 항목과 그 다음 항목(없으면 끝)의 행 */
	Assert(state->posindex != NULL);
	prev = state->rowstrimmed +
		(((target - state->rowstrimmed) >> state->posshift) << state->posshift);
	next = Min(prev + ((int64) 1 << state->posshift), state->tuples);

	start = prev;
	steps = jump_steps(state, prev, target);
	if (jump_steps(state, next, target) < steps)
	{
		start = next;
		steps = jump_steps(state, next, target);
	}

	/* 현재 위치에서 차례로 이동하는 스텝 수 */
	if (target >= readptr->row)
		cur = target - readptr->row;
	else
	{
		/* tuplestore_seek는 EXEC_FLAG_BACKWARD일 때만 뒤로 이동한다 */
		Assert(state->backward);
		cur = readptr->row - target;
	}

	/*
	 * 비활성 읽기 포인터의 행과 파일 위치는 정확하다.  지금까지의 모든 방법이
	 * 한 스텝보다 많이 들 때만 포인터들을 탐색한다.  대부분의 이동은 한
	 * 행씩이기 때문이다.
	 */
	if (Min(cur, steps) > 1)
	{
		for (int i = 0; i < state->readptrcount; i++)
		{
			TSReadPointer *other = &state->readptrs[i];
			int64		dist;

			if (i == state->activeptr || other->eof_reached)
				continue;
			dist = jump_steps(state, other->row, target);
			if (dist < steps)
			{
				steps = dist;
				start = other->row;
				anchor = i;
			}
		}
	}

	/*
	 * 그것이 더 길지 않으면 현재 위치에서 차례로 이동한다.  역방향 이동은
	 * 스텝 비용이 더 크므로 동점이면 진다.
	 */
	if (target >= readptr->row ? cur <= steps : cur < steps)
		return;

	/* 끝에는 색인 항목이 없으므로, 그 위치는 쓰기 위치이다 */
	if (anchor >= 0)
	{
		file = state->readptrs[anchor].file;
		offset = state->readptrs[anchor].offset;
	}
	else if (start == state->tuples)
	{
		file = state->writepos_file;
		offset = state->writepos_offset;
	}
	else
	{
		int64		idx = (start - state->rowstrimmed) >> state->posshift;

		Assert(idx < state->posindexsize);
		file = state->posindex[idx].file;
		offset = state->posindex[idx].offset;
	}

	if (BufFileSeek(state->myfile, file, offset, SEEK_SET) != 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not seek in tuplestore temporary file")));
	readptr->row = start;
}

/*
 * release_heldtuple - free the tuple held for a slot by tuplestore_trim()
 */
static void
release_heldtuple(Tuplestorestate *state)
{
	if (state->heldtuple == NULL)
		return;
	FREEMEM(state, GetMemoryChunkSpace(state->heldtuple));
	pfree(state->heldtuple);
	state->heldtuple = NULL;
}

/*
 * switch_to_readfile - switch from state TSS_WRITEFILE to TSS_READFILE
 *
 * Save the write position and seek to the active read pointer's position.
 */
static void
switch_to_readfile(Tuplestorestate *state)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];

	Assert(state->status == TSS_WRITEFILE);
	if (unlikely(PUT_FAILED(state)))
		undo_failed_put(state);
	BufFileTell(state->myfile,
				&state->writepos_file, &state->writepos_offset);
	hold_block(state, -1, BufFileTellBlock(state->myfile));
	if (!readptr->eof_reached)
		if (BufFileSeek(state->myfile,
						readptr->file, readptr->offset,
						SEEK_SET) != 0)
			ereport(ERROR,
					(errcode_for_file_access(),
					 errmsg("could not seek in tuplestore temporary file")));
	state->status = TSS_READFILE;
}

/*
 * undo_failed_put - 저장소를 실패한 put 이전 상태로 둔다
 *
 * 실패한 put의 튜플은 저장소에 추가된 적이 없으므로 여기서 해제한다.  실패한
 * 쓰기는 파일을 putstart까지 잘라내서 되돌린다.  put은 그 밖의 것을 아무것도
 * 바꾸지 않았기 때문이다(tuplestore_puttuple_common() 참조).  도중에 실패한
 * 덤프는 그 튜플 없이 마치며, 그러면 저장소는 전에 담던 행들을 파일에 담는다.
 * 그것이 다시 실패하면 다음 호출이 다시 시도한다.
 */
static void
undo_failed_put(Tuplestorestate *state)
{
	if (state->puttuple)
	{
		FREEMEM(state, GetMemoryChunkSpace(state->puttuple));
		heap_free_minimal_tuple(state->puttuple);
		state->puttuple = NULL;
	}
	if (state->status == TSS_INMEM)
		return;

	/* 파일 상태에는 늘 색인이 있고, 실패한 덤프도 빠진 항목을 남기지 않는다 */
	Assert(state->posindex != NULL);
	if (state->putstart_file >= 0)
	{
		BufFileTruncateTemp(state->myfile, state->putstart_file,
							state->putstart_offset);
		if (BufFileSeek(state->myfile, state->putstart_file,
						state->putstart_offset, SEEK_SET) != 0)
			ereport(ERROR,
					(errcode_for_file_access(),
					 errmsg("could not seek in tuplestore temporary file")));
		state->putstart_file = -1;
	}
	if (state->memtuples != NULL)
		dumptuples(state);
}

/*
 * step_record_forward - move the temp file position forward by one tuple
 *
 * Returns false, without moving, at the end of the file.
 */
static bool
step_record_forward(Tuplestorestate *state)
{
	unsigned int tuplen = getlen(state, true);
	pgoff_t		rest;

	if (tuplen == 0)
		return false;
	if (state->backward)
		rest = tuplen;
	else
		rest = tuplen - sizeof(unsigned int);
	if (BufFileSeek(state->myfile, 0, rest, SEEK_CUR) != 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not seek in tuplestore temporary file")));
	return true;
}

/*
 * step_record_backward - move the temp file position backward by one tuple
 *
 * Returns false, without moving, at the start of the file.
 */
static bool
step_record_backward(Tuplestorestate *state)
{
	unsigned int tuplen;

	Assert(state->backward);
	if ((tuplen = getlen(state, false)) == 0)
		return false;
	if (BufFileSeek(state->myfile, 0,
					-(pgoff_t) (tuplen + sizeof(unsigned int)),
					SEEK_CUR) != 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not seek in tuplestore temporary file")));
	return true;
}

/*
 * tuplestore_rescan		- rewind the active read pointer to start
 */
void
tuplestore_rescan(Tuplestorestate *state)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];

	Assert(readptr->eflags & EXEC_FLAG_REWIND);
	/* REWIND should have prevented trimming any tuples */
	Assert(state->rowstrimmed == 0);

	switch (state->status)
	{
		case TSS_INMEM:
			readptr->eof_reached = false;
			readptr->row = 0;
			readptr->current = 0;
			break;
		case TSS_WRITEFILE:
			/* 실패한 덤프를 먼저 마친다; 덤프는 current로 pos를 설정한다 */
			if (unlikely(PUT_FAILED(state)))
				undo_failed_put(state);
			readptr->eof_reached = false;
			readptr->row = 0;
			readptr->file = 0;
			readptr->offset = 0;
			hold_block(state, state->activeptr, 0);
			break;
		case TSS_READFILE:
			readptr->eof_reached = false;
			readptr->row = 0;
			if (BufFileSeek(state->myfile, 0, 0, SEEK_SET) != 0)
				ereport(ERROR,
						(errcode_for_file_access(),
						 errmsg("could not seek in tuplestore temporary file")));
			break;
		default:
			elog(ERROR, "invalid tuplestore state");
			break;
	}
}

/*
 * tuplestore_copy_read_pointer - copy a read pointer's state to another
 */
void
tuplestore_copy_read_pointer(Tuplestorestate *state,
							 int srcptr, int destptr)
{
	TSReadPointer *sptr = &state->readptrs[srcptr];
	TSReadPointer *dptr = &state->readptrs[destptr];
	int64		dheld;

	Assert(srcptr >= 0 && srcptr < state->readptrcount);
	Assert(destptr >= 0 && destptr < state->readptrcount);

	/* Assigning to self is a no-op */
	if (srcptr == destptr)
		return;

	check_read_pointer_rows(state);

	/* dptr 자신의 점유를 유지한다; 아래의 hold_block()이 그것을 풀어야 한다 */
	dheld = dptr->heldblk;

	if (dptr->eflags != sptr->eflags)
	{
		/* Possible change of overall eflags, so copy and then recompute */
		int			eflags;
		int			i;

		*dptr = *sptr;
		eflags = state->readptrs[0].eflags;
		for (i = 1; i < state->readptrcount; i++)
			eflags |= state->readptrs[i].eflags;
		state->eflags = eflags;
	}
	else
		*dptr = *sptr;
	dptr->heldblk = dheld;

	switch (state->status)
	{
		case TSS_INMEM:
		case TSS_WRITEFILE:
			/* no work */
			break;
		case TSS_READFILE:

			/*
			 * This case is a bit tricky since the active read pointer's
			 * position corresponds to the seek point, not what is in its
			 * variables.  Assigning to the active requires a seek, and
			 * assigning from the active requires a tell, except when
			 * eof_reached.
			 */
			if (destptr == state->activeptr)
			{
				if (dptr->eof_reached)
				{
					if (BufFileSeek(state->myfile,
									state->writepos_file,
									state->writepos_offset,
									SEEK_SET) != 0)
						ereport(ERROR,
								(errcode_for_file_access(),
								 errmsg("could not seek in tuplestore temporary file")));
				}
				else
				{
					if (BufFileSeek(state->myfile,
									dptr->file, dptr->offset,
									SEEK_SET) != 0)
						ereport(ERROR,
								(errcode_for_file_access(),
								 errmsg("could not seek in tuplestore temporary file")));
				}
			}
			else if (srcptr == state->activeptr)
			{
				if (!dptr->eof_reached)
					BufFileTell(state->myfile,
								&dptr->file,
								&dptr->offset);
			}
			break;
		default:
			elog(ERROR, "invalid tuplestore state");
			break;
	}
	/* dptr의 새 블록을 점유한다; 활성 포인터 점유는 follow_block()이 정한다 */
	if (state->status == TSS_READFILE && destptr == state->activeptr)
		hold_block(state, destptr, -1);
	else if (state->status == TSS_READFILE && srcptr == state->activeptr)
		hold_block(state, destptr, dptr->eof_reached ? -1 :
				   BufFileTellBlock(state->myfile));
	else if (state->status != TSS_INMEM)
		hold_block(state, destptr, sptr->heldblk);
}

/*
 * tuplestore_trim	- remove all no-longer-needed tuples
 *
 * Calling this function authorizes the tuplestore to delete all tuples
 * before the oldest read pointer, if no read pointer is marked as requiring
 * REWIND capability.  However, such deletion doesn't change the absolute
 * row numbers associated with tuples or read pointer positions.
 *
 * Note: this is obviously safe if no pointer has BACKWARD capability either.
 * If a pointer is marked as BACKWARD but not REWIND capable, it means that
 * the pointer can be moved backward but not before the oldest other read
 * pointer.
 */
void
tuplestore_trim(Tuplestorestate *state)
{
	int			oldest;
	int			nremove;
	int			i;

	/*
	 * Truncation is disallowed if any read pointer requires rewind
	 * capability.
	 */
	if (state->eflags & EXEC_FLAG_REWIND)
		return;

	/*
	 * We don't bother trimming temp files since it usually would mean more
	 * work than just letting them sit in kernel buffers until they age out.
	 */
	if (state->status != TSS_INMEM)
		return;

	check_read_pointer_rows(state);

	/* Find the oldest read pointer */
	oldest = state->memtupcount;
	for (i = 0; i < state->readptrcount; i++)
	{
		if (!state->readptrs[i].eof_reached)
			oldest = Min(oldest, state->readptrs[i].current);
	}

	/*
	 * Note: you might think we could simply free all the tuples before the
	 * oldest "current", since that one is the next to be returned.  However,
	 * since tuplestore_gettuple returns a direct pointer to our internal copy
	 * of the tuple, it's likely that the caller has still got the tuple just
	 * before "current" referenced in a slot.  So we remove that tuple from
	 * the array like the others, but temporarily keep it in heldtuple instead
	 * of freeing it.  It is then not a position any read pointer can move to.
	 * (Strictly speaking, we could require such callers to use the "copy"
	 * flag to tuplestore_gettupleslot, but for efficiency we allow this one
	 * case to not use "copy".)
	 */
	nremove = oldest;
	if (nremove <= state->memtupdeleted)
		return;					/* nothing to do */

	Assert(nremove <= state->memtupcount);

	/* before freeing any memory, update the statistics */
	tuplestore_updatemax(state);

	/* Any tuple held from an earlier trim is older still, so free it now */
	release_heldtuple(state);

	/* Release no-longer-needed tuples, except the last one */
	for (i = state->memtupdeleted; i < nremove - 1; i++)
	{
		FREEMEM(state, GetMemoryChunkSpace(state->memtuples[i]));
		pfree(state->memtuples[i]);
		state->memtuples[i] = NULL;
		/* As in dumptuples(), increment memtupdeleted synchronously */
		state->memtupdeleted++;
		state->rowstrimmed++;
	}

	/* Hold the last one instead, as a caller may still have it in a slot */
	state->heldtuple = state->memtuples[i];
	state->memtuples[i] = NULL;
	state->memtupdeleted++;
	state->rowstrimmed++;

	Assert(state->memtupdeleted == nremove);

	/*
	 * If nremove is less than 1/8th memtupcount, just stop here, leaving the
	 * "deleted" slots as NULL.  This prevents us from expending O(N^2) time
	 * repeatedly memmove-ing a large pointer array.  The worst case space
	 * wastage is pretty small, since it's just pointers and not whole tuples.
	 */
	if (nremove < state->memtupcount / 8)
		return;

	/*
	 * Slide the array down and readjust pointers.
	 *
	 * It is extremely common for there to be exactly one non-removed tuple;
	 * so optimize that case.
	 */
	if (state->memtupcount - nremove == 1)
		state->memtuples[0] = state->memtuples[nremove];
	else
		memmove(state->memtuples, state->memtuples + nremove,
				(state->memtupcount - nremove) * sizeof(void *));

	state->memtupdeleted = 0;
	state->memtupcount -= nremove;
	for (i = 0; i < state->readptrcount; i++)
	{
		if (!state->readptrs[i].eof_reached)
			state->readptrs[i].current -= nremove;
	}

	check_read_pointer_rows(state);
}

/*
 * Validate each read pointer's absolute row number against other state.
 */
#ifdef USE_ASSERT_CHECKING
static void
check_read_pointer_rows(Tuplestorestate *state)
{
	/* base is the row number of memtuples[0], if we're in INMEM state */
	int64		base = state->tuples - state->memtupcount;

	if (state->status == TSS_INMEM)
		Assert(base == state->rowstrimmed - state->memtupdeleted);

	for (int i = 0; i < state->readptrcount; i++)
	{
		TSReadPointer *readptr = &state->readptrs[i];

		if (readptr->eof_reached)
			continue;			/* row is not valid in eof_reached state */
		/* row mustn't be before oldest tuple, nor beyond the EOF point */
		Assert(readptr->row >= state->rowstrimmed &&
			   readptr->row <= state->tuples);
		if (state->status == TSS_INMEM)
			Assert(readptr->row == base + readptr->current);
		/* in the file states there's no equivalently simple check */
	}
}
#endif

/*
 * create_tempfile - 덤프할 때처럼 저장소의 임시 파일을 만든다
 */
static void
create_tempfile(Tuplestorestate *state)
{
	ResourceOwner oldowner;
	MemoryContext oldcxt;

	/* 임시 파일이 적절한 테이블스페이스에 만들어지도록 한다 */
	PrepareTempTablespaces();

	/* 파일을 저장소의 ResourceOwner에 연결한다 */
	oldowner = CurrentResourceOwner;
	CurrentResourceOwner = state->resowner;

	/*
	 * state->context는 generation 컨텍스트여서 BufFile 관련 할당에는
	 * 이상적이지 않으므로, state->context에서 다른 컨텍스트로 전환한다.
	 */
	oldcxt = MemoryContextSwitchTo(state->context->parent);

	state->myfile = BufFileCreateTemp(state->interXact);

	MemoryContextSwitchTo(oldcxt);

	CurrentResourceOwner = oldowner;
}

/*
 * tuplestore_updatemax
 *		Update the maximum space used by this tuplestore and the method used
 *		for storage.
 */
static void
tuplestore_updatemax(Tuplestorestate *state)
{
	if (state->status == TSS_INMEM)
		state->maxSpace = Max(state->maxSpace,
							  state->allowedMem - state->availMem);
	else
	{
		state->maxSpace = Max(state->maxSpace,
							  BufFileSize(state->myfile));

		/*
		 * usedDisk never gets set to false again after spilling to disk, even
		 * if tuplestore_clear() is called and new tuples go to memory again.
		 */
		state->usedDisk = true;
	}
}

/*
 * tuplestore_get_stats
 *		Obtain statistics about the maximum space used by the tuplestore.
 *		These statistics are the maximums and are not reset by calls to
 *		tuplestore_trim() or tuplestore_clear().
 */
void
tuplestore_get_stats(Tuplestorestate *state, bool *used_disk, int64 *max_space)
{
	tuplestore_updatemax(state);

	*used_disk = state->usedDisk;
	*max_space = state->maxSpace;
}

/*
 * tuplestore_in_memory
 *
 * Returns true if the tuplestore has not spilled to disk since it was
 * created or last cleared.
 *
 * XXX exposing this is a violation of modularity ... should get rid of it.
 */
bool
tuplestore_in_memory(Tuplestorestate *state)
{
	return (state->status == TSS_INMEM);
}


/*
 * Tape interface routines
 */

/*
 * forget_held_blocks - 새 파일이나 비워진 파일을 위해 점유와 캐시된 길이
 * 워드를 지운다
 */
static void
forget_held_blocks(Tuplestorestate *state)
{
	for (int i = 0; i < state->readptrcount; i++)
	{
		state->readptrs[i].heldblk = -1;
		state->readptrs[i].backlenpos.file = -1;
	}
	state->writeblk = -1;
}

/*
 * hold_pointers_at - memtuples 인덱스 'current'에 있는 읽기 포인터들이
 * 'blk'를 점유한다
 */
static void
hold_pointers_at(Tuplestorestate *state, int current, int64 blk)
{
	for (int j = 0; j < state->readptrcount; j++)
	{
		if (state->readptrs[j].current == current &&
			!state->readptrs[j].eof_reached)
			hold_block(state, j, blk);
	}
}

/*
 * hold_block - 읽기 포인터 'ptr'(-1이면 쓰기 쪽)이 현재 블록 대신 블록
 * 'blk'를 점유하게 한다
 *
 * BufFile은 점유된 블록의 버퍼를 결코 재사용하지 않는다.  'blk'가 -1이거나
 * 버퍼에 없는 블록이면 아무것도 점유하지 않는다.  멈춰 있는 포인터는 자신이
 * 있는 블록을 점유한다.  활성 읽기 포인터나 쓰기 쪽은 블록이 바뀔 때
 * follow_block()으로 자신의 점유를 옮긴다.
 */
static void
hold_block(Tuplestorestate *state, int ptr, int64 blk)
{
	int64	   *held = ptr >= 0 ? &state->readptrs[ptr].heldblk : &state->writeblk;

	if (*held == blk)
		return;
	if (*held >= 0)
		BufFileUnholdBlock(state->myfile, *held);
	*held = blk >= 0 && BufFileHoldBlock(state->myfile, blk) ? blk : -1;
}

/*
 * follow_block - 활성 읽기 포인터나 쓰기 쪽의 점유를 지금 있는 블록 'blk'로
 * 옮긴다
 *
 * 위치가 블록의 맨 처음일 때처럼 'blk'가 아직 버퍼에 없으면, 이전 블록은
 * 나중 호출까지 점유된 채로 남는다.
 */
static inline void
follow_block(Tuplestorestate *state, int ptr, int64 blk)
{
	int64	   *held = ptr >= 0 ? &state->readptrs[ptr].heldblk : &state->writeblk;

	if (blk != *held && BufFileHoldBlock(state->myfile, blk))
	{
		if (*held >= 0)
			BufFileUnholdBlock(state->myfile, *held);
		*held = blk;
	}
}

/*
 * getlen - 위치의 길이 워드를 어느 방향으로든 읽는다
 *
 * 정방향이면 앞쪽 길이 워드를 읽고 그 뒤로 이동한다.  역방향이면 위치 바로
 * 앞의 뒤쪽 길이 워드를 읽으며, 위치는 움직이지 않는다.  파일의 끝(또는
 * 시작)에서는 0을 반환한다.
 */
static unsigned int
getlen(Tuplestorestate *state, bool forward)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];
	unsigned int len;
	size_t		nbytes;

	if (forward)
		nbytes = BufFileReadMaybeEOF(state->myfile, &len, sizeof(len), true);
	else
	{
		TSFilePos	pos = tell_tuple_pos(state);

		/*
		 * 여기서 전에 읽은 워드는 여전히 유효하다.  파일은 읽은 부분 아래로는
		 * 결코 잘리지 않기 때문이다.  이것을 다시 읽지 않으므로, 역방향 스캔은
		 * 위치 앞의 튜플을 읽고 나면 그 위치의 블록을 놓아줄 수 있다.
		 */
		if (pos.file == readptr->backlenpos.file &&
			pos.offset == readptr->backlenpos.offset)
			return readptr->backlen;
		nbytes = BufFilePeekBackward(state->myfile, &len, sizeof(len), 0);
		if (nbytes != 0)
		{
			readptr->backlenpos = pos;
			readptr->backlen = len;
		}
	}
	if (nbytes == 0)
		return 0;
	else
		return len;
}


/*
 * Routines specialized for HeapTuple case
 *
 * The stored form is actually a MinimalTuple, but for largely historical
 * reasons we allow COPYTUP to work from a HeapTuple.
 *
 * Since MinimalTuple already has length in its first word, we don't need
 * to write that separately.
 */

static void *
copytup_heap(Tuplestorestate *state, void *tup)
{
	MinimalTuple tuple;

	tuple = minimal_tuple_from_heap_tuple((HeapTuple) tup, 0);
	USEMEM(state, GetMemoryChunkSpace(tuple));
	return tuple;
}

static void
writetup_heap(Tuplestorestate *state, void *tup)
{
	MinimalTuple tuple = (MinimalTuple) tup;

	/* the part of the MinimalTuple we'll write: */
	char	   *tupbody = (char *) tuple + MINIMAL_TUPLE_DATA_OFFSET;
	unsigned int tupbodylen = tuple->t_len - MINIMAL_TUPLE_DATA_OFFSET;

	/* total on-disk footprint: */
	unsigned int tuplen = tupbodylen + sizeof(int);

	BufFileWrite(state->myfile, &tuplen, sizeof(tuplen));
	BufFileWrite(state->myfile, tupbody, tupbodylen);
	if (state->backward)		/* need trailing length word? */
		BufFileWrite(state->myfile, &tuplen, sizeof(tuplen));

	FREEMEM(state, GetMemoryChunkSpace(tuple));
	heap_free_minimal_tuple(tuple);
}

/*
 * tuple_file_size - writetup_heap()이 튜플 하나에 대해 쓰는 바이트 수
 */
static int64
tuple_file_size(void *tup, bool backward)
{
	MinimalTuple tuple = (MinimalTuple) tup;
	int64		len = tuple->t_len - MINIMAL_TUPLE_DATA_OFFSET + sizeof(int);

	return backward ? len + sizeof(int) : len;
}

/*
 * dump_file_size - 메모리에 있는 행들에 대해 dumptuples()가 쓰고, 이어서
 * 파일 상태에서 'tuple'의 put이 쓸 바이트 수
 */
static int64
dump_file_size(Tuplestorestate *state, void *tuple)
{
	bool		backward = (state->eflags & EXEC_FLAG_BACKWARD) != 0;
	int64		total = tuple_file_size(tuple, backward);

	Assert(state->writetup == writetup_heap);
	for (int i = state->memtupdeleted; i < state->memtupcount; i++)
		total += tuple_file_size(state->memtuples[i], backward);
	return total;
}

static void *
readtup_heap(Tuplestorestate *state, unsigned int len, bool forward)
{
	unsigned int tupbodylen = len - sizeof(int);
	unsigned int tuplen = tupbodylen + MINIMAL_TUPLE_DATA_OFFSET;
	MinimalTuple tuple = (MinimalTuple) palloc(tuplen);
	char	   *tupbody = (char *) tuple + MINIMAL_TUPLE_DATA_OFFSET;

	tuple->t_len = tuplen;
	if (forward)
	{
		/* 튜플 본체를 읽어 들인다 */
		BufFileReadExact(state->myfile, tupbody, tupbodylen);
		if (state->backward)	/* 뒤쪽 길이 워드가 필요한가? */
			BufFileReadExact(state->myfile, &tuplen, sizeof(tuplen));
		return tuple;
	}

	/* 역방향: getlen()이 뒤쪽 길이 워드를 캐시해 두었으므로 건너뛴다 */
	Assert(state->backward);
	BufFilePeekBackward(state->myfile, tupbody, tupbodylen,
						sizeof(unsigned int));
	return tuple;
}
