/*-------------------------------------------------------------------------
 *
 * tuplestore.c
 *	  Generalized routines for temporary tuple storage.
 *
 * This module handles temporary storage of tuples for purposes such
 * as Materialize nodes, CTE scans, etc.  It is essentially
 * a dumbed-down version of tuplesort.c; it does no sorting of tuples
 * but can only store and regurgitate a sequence of tuples.  However,
 * because no sort is required, it is allowed to start reading the sequence
 * before it has all been written.  This is particularly useful for cursors,
 * because it allows random access within the already-scanned portion of
 * a query without having to process the underlying scan to completion.
 * Also, it is possible to support multiple independent read pointers.
 *
 * A temporary file is used to handle the data if it exceeds the
 * space limit specified by the caller.
 *
 * The (approximate) amount of memory allowed to the tuplestore is specified
 * in kilobytes by the caller.  We absorb tuples and simply store them in an
 * in-memory array as long as we haven't exceeded maxKBytes.
 * maxKBytes를 넘으면 모든 튜플을 임시 파일로 덤프하고 이후 필요할 때 그
 * 파일에서 읽는다.  저장소가 역방향으로 읽힐 수 있으면 두 번째 임시 파일이
 * 모든 행의 위치를 보관하므로, seek은 아무리 멀리 가도 한 번의 점프이다.
 * 그렇지 않으면 각 행 앞에 길이 워드가 있고, seek은 그 사이의 행들을
 * 건너간다.
 *
 * Upon creation, a tuplestore supports a single read pointer, numbered 0.
 * 추가 읽기 포인터는 tuplestore_alloc_read_pointer로 만들 수 있고, 다 쓰면
 * tuplestore_free_read_pointer로 반납하며, 나중의 할당이 해제된 슬롯을
 * 재사용한다.  0번 포인터는 해제할 수 없다.
 * Mark/restore behavior is supported by copying read pointers.
 *
 * 역방향 스캔은 호출자가 그 기능을 요청할 때만 허용된다.  기능 요청은
 * tuplestore에 튜플을 넣기 전에 해야 한다(tuplestore_set_eflags와
 * tuplestore_alloc_read_pointer 참조).  되감기는 보통 허용되지만
 * tuplestore_set_eflags로 끌 수 있다.  모든 읽기 포인터에 대해 되감기를 끄면
 * 메모리 사용을 최소화하도록 tuplestore를 가장 오래된 읽기 지점에서 자를 수
 * 있게 된다.  (실제로 자르기가 일어나려면 호출자가 적절한 시점에
 * tuplestore_trim을 명시적으로 호출해야 한다.)
 *
 * 참고: TSS_WRITEFILE 상태에서 임시 파일의 seek 위치는 항상 파일의 끝인
 * 현재 쓰기 위치이거나, put이 실패한 튜플 안(putstart 참조)이다.
 * TSS_READFILE 상태에서 임시 파일의 seek 위치는 활성 읽기 포인터의
 * 위치이거나, 그 포인터가 실패한 읽기나 seek 뒤 EOF에 있으면 어디든 될 수
 * 있으며(TSReadPointer 참조), 그 읽기 포인터는 최신으로 유지되지 않는다.
 * 다른 상태로 전환하거나 다른 읽기 포인터를 활성화하기 전에
 * BufFileTellPos()로 그것을 갱신한다.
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
 * State for a single read pointer.
 *
 * eflags shows the capability flags required for this pointer (which can
 * be different from one pointer to another).
 *
 * eof_reached is set true when the pointer is moved to EOF, as by a forward
 * read that fails to fetch another tuple.
 * 이것이 true인 동안 포인터의 읽기 위치는 암묵적으로 쓰기 위치와 같으며,
 * row/current/pos를 유지하지 않는다.  이 규칙 덕분에 쓸 때마다 그런 읽기
 * 포인터를 갱신하지 않아도 된다.  파일 상태의 읽기도 튜플을 다 읽을 때까지
 * 이것을 설정해 두므로, 도중에 실패한 읽기는 포인터를 EOF에 남긴다.  그 뒤
 * EOF를 벗어나는 경로는 무엇이든 위치를 (색인, 저장된 pos, 파일의 시작에서,
 * 또는 put이면 방금 쓴 행으로) 곧바로 설정하며, 파일이 남겨진 위치는 결코
 * 믿지 않는다.
 *
 * unused는 tuplestore_free_read_pointer()가 설정한다.  그러면 그 슬롯은
 * EOF에 머물고, 블록을 점유하지 않으며, tuplestore_alloc_read_pointer()가
 * 재사용하기를 기다린다.
 *
 * row is the absolute row number of the next record to be read by this
 * pointer, counting from 0 as the first record inserted after tuplestore
 * creation or tuplestore_clear().  (Note that tuplestore_trim() does not
 * renumber rows, though it does make earlier rows inaccessible.)
 *
 * current is valid only in state INMEM: it is the pointer's current read
 * position as an index into the in-memory array.
 *
 * pos는 INMEM이 아닌 상태에서 유효하다.  하위 BufFile에서의 포인터의 현재
 * 읽기 위치이다.  WRITEFILE 상태에서는 모든 포인터의 pos 필드가 유효하다.
 * READFILE 상태에서는 비활성 읽기 포인터의 pos가 유효하지만, 활성 읽기
 * 포인터는 암묵적으로 임시 파일의 seek 위치와 같은 위치를 가지며, 그 pos
 * 필드는 갱신하지 않는다.  undo_failed_put()이 도중에 실패한 덤프를 마칠
 * 때까지, 아직 메모리에 있는 행에 놓인 포인터는 계속 current를 사용한다.
 */
typedef struct
{
	int			eflags;			/* capability flags */
	bool		eof_reached;	/* read has reached EOF */
	bool		unused;			/* 해제되어 재사용을 기다림 */
	int64		heldblk;		/* BufFile에서 점유한 파일 블록, 없으면 -1 */
	int64		idxheldblk;		/* 점유한 색인 파일 블록, 없으면 -1 */
	/* remaining fields are only valid when !eof_reached */
	int64		row;			/* next absolute row number to read */
	/* fields only valid in INMEM state: */
	int			current;		/* next array index to read */
	/* fields only valid in WRITEFILE/READFILE state: */
	int64		pos;			/* 임시 파일 내 바이트 위치 */
} TSReadPointer;

/*
 * Private state of a Tuplestore operation.
 */
struct Tuplestorestate
{
	TupStoreStatus status;		/* enumerated value as shown above */
	int			eflags;			/* capability flags (OR of pointers' flags) */
	bool		interXact;		/* keep open through transactions? */
	bool		use_stones;		/* tuplestore_use_stepping_stones() 참조 */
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
	 * 'len' 바이트의 저장된 튜플을 테이프에서 메모리로 다시 읽어 오는
	 * 함수.  palloc된 사본을 만들어 반환하고, 소비한 메모리 공간만큼
	 * state->availMem을 줄인다.
	 */
	void	   *(*readtup) (Tuplestorestate *state, unsigned int len);

	/*
	 * This array holds pointers to tuples in memory if we are in state INMEM.
	 * 파일로의 덤프가 성공하고 나면 이 배열은 해제되어 NULL이다.
	 *
	 * When memtupdeleted > 0, the first memtupdeleted pointers are already
	 * released due to a tuplestore_trim() operation, but we haven't expended
	 * the effort to slide the remaining pointers down.  These unused pointers
	 * are set to NULL to catch any invalid accesses.  Note that memtupcount
	 * includes these deleted pointers.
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
	 * 읽기 위치는 읽기 포인터에 있다.  쓰기 위치는 항상 파일의 끝이다.
	 */
	TSReadPointer *readptrs;	/* array of read pointers */
	int			activeptr;		/* index of the active read pointer */
	int			readptrcount;	/* 사용 중이거나 해제된 슬롯 수 */
	int			readptrsinuse;	/* 사용 중인 슬롯 수 */
	int			readptrsize;	/* allocated length of readptrs array */

	/*
	 * 파일 상태에서 idxfile은 모든 행과 그 뒤 파일의 끝에 대해 절대 행
	 * idxbase + i의 데이터 파일 위치를 바이트 8 * i에 담으므로, 행 r의
	 * 길이는 pos[r + 1] - pos[r] 바이트이다.  데이터 파일에는 튜플 본체만
	 * 있다.  EXEC_FLAG_BACKWARD가 없는 저장소에는 색인 파일이 없다.  그
	 * 데이터 파일은 각 본체 앞에 길이 워드를 두며, 정방향으로만 읽고 seek한다.
	 */
	BufFile    *idxfile;
	int64		idxbase;
	int64		idxentries;		/* 온전히 쓰인 항목 수 */

	/* 쓰기 쪽이 BufFile에서 점유한 블록, 또는 -1; hold_block() 참조 */
	int64		writeblk;
	int64		idxwriteblk;	/* 그리고 색인 파일에서 */

	/*
	 * putstart는 put이나 덤프가 파일에 쓰고 있는 행이 시작된 위치이다.
	 * puttuple은 진행 중인 put의 튜플이다.  실패한 put은
	 * undo_failed_put()을 위해 둘 중 어느 것이든 설정된 채로 남길 수 있다.
	 * 진행 중인 put이 없으면 둘은 -1과 NULL이다.
	 */
	int64		putstart;
	void	   *puttuple;

	/*
	 * 현재 상태에서 튜플을 넣고 가져오는 함수로, 상태가 바뀔 때마다
	 * set_access()가 고른다.  put은 실패할 수 있는 put이 진행되는 동안
	 * put_undo이고, 그 put이 실패하면 그대로 남는다.
	 */
	void		(*put) (Tuplestorestate *state, void *tuple);
	void	   *(*get) (Tuplestorestate *state, bool forward, bool *should_free);
};

/*
 * memtuples 배열의 초기 크기; ALLOCSET_SEPARATE_THRESHOLD보다 커야 한다.
 * grow_memtuples()의 주석 참조.
 */
#define TUPLESTORE_INITIAL_MEMTUPSIZE \
	Max(16384 / sizeof(void *), ALLOCSET_SEPARATE_THRESHOLD / sizeof(void *) + 1)

#define COPYTUP(state,tup)	((*(state)->copytup) (state, tup))
#define WRITETUP(state,tup) ((*(state)->writetup) (state, tup))
#define READTUP(state,len)	((*(state)->readtup) (state, len))
#define LACKMEM(state)		((state)->availMem < 0)
#define USEMEM(state,amt)	((state)->availMem -= (amt))
#define FREEMEM(state,amt)	((state)->availMem += (amt))

/*
 * put이 도중에 실패해서 undo_failed_put()이 할 일이 남았는가?  putstart,
 * puttuple, memtuples 참조.
 */
#define PUT_FAILED(state) \
	((state)->puttuple != NULL || (state)->putstart >= 0 || \
	 ((state)->status != TSS_INMEM && (state)->memtuples != NULL))

/*
 * 다음 튜플을 만들기 전에 실패한 put을 되돌려, 되돌리기에서 오류가 나도
 * 새 튜플이 새지 않게 한다.  put이 실패했을 수 있는 것은 put이 put_undo일
 * 때뿐이다.
 */
#define UNDO_FAILED_PUT(state) \
	do { \
		if (unlikely((state)->put == put_undo)) \
			undo_failed_put(state); \
	} while (0)

/*--------------------
 *
 * NOTES about on-tape representation of tuples:
 *
 * 데이터 파일은 저장된 튜플을 차례로 담는다.  저장된 튜플은 튜플의 메모리
 * 내 표현과 같지 않아도 된다 --- 필요한 변환은 무엇이든 writetup과 readtup
 * 루틴의 몫이다.  색인 파일이 있으면, 그 파일이 모든 튜플의 데이터 파일
 * 위치와 그 뒤에 데이터 파일의 끝을 각각 int64로 담으므로 튜플의 길이는
 * 이웃한 두 항목의 차이이고, 튜플 사이에는 아무것도 없다.  색인 파일이
 * 없으면 writetup은 각 튜플 앞에 unsigned int 길이를 쓴다.
 *
 * 어느 쪽이든 readtup이 호출될 때 테이프는 튜플 데이터의 시작에 위치해
 * 있으며, readtup은 'len' 바이트를 읽고 그 너머로 전진해야 한다.
 *
 * The write/read routines can make use of the tuple description data
 * stored in the Tuplestorestate record, if needed. They are also expected
 * to adjust state->availMem by the amount of memory space (not tape space!)
 * released or consumed.  There is no error return from either writetup
 * or readtup; they should ereport() on failure.
 *
 *
 * NOTES about memory consumption calculations:
 *
 * We count space allocated for tuples against the maxKBytes limit,
 * plus the space used by the variable-size array memtuples.
 * BufFile들의 버퍼는 계산에 넣지 않는다.  쓰기 쪽과 읽기 포인터들은 각
 * 파일의 블록을 많아야 하나씩 점유하며, 그중 움직이고 있는 하나는 아무것도
 * 점유하지 않는다(hold_block() 참조).  BufFile은 버퍼 풀이 점유된 블록마다
 * 하나씩, 움직이는 위치에 하나, 그리고 temp_file_extra_buffers개를 더한
 * 수보다 적을 때만 새 버퍼를 할당한다.
 * We don't worry about the size of the read pointer array, either.
 *
 * Note that we count actual space used (as shown by GetMemoryChunkSpace)
 * rather than the originally-requested size.  This is important since
 * palloc can add substantial overhead.  It's not a complete answer since
 * we won't count any wasted space in palloc allocation blocks, but it's
 * a lot better than what we were doing before 7.3.
 *
 *--------------------
 */


static Tuplestorestate *tuplestore_begin_common(int eflags,
												bool interXact,
												int maxKBytes);
static void set_access(Tuplestorestate *state);
static void put_inmem(Tuplestorestate *state, void *tuple);
static void put_writefile(Tuplestorestate *state, void *tuple);
static void put_readfile(Tuplestorestate *state, void *tuple);
static void put_undo(Tuplestorestate *state, void *tuple);
static void *get_inmem(Tuplestorestate *state, bool forward,
					   bool *should_free);
static void *get_writefile(Tuplestorestate *state, bool forward,
						   bool *should_free);
static void *get_readfile(Tuplestorestate *state, bool forward,
						  bool *should_free);
static void *get_readfile_index(Tuplestorestate *state, bool forward,
								bool *should_free);
static void dumptuples(Tuplestorestate *state);
static void begin_idxfile(Tuplestorestate *state);
static void end_idxfile(Tuplestorestate *state);
static void append_tuple_end(Tuplestorestate *state, int64 row, int64 end);
static int64 lookup_tuple_pos(Tuplestorestate *state, int64 row);
static void seek_data(Tuplestorestate *state, int64 pos);
static bool seek_forward(Tuplestorestate *state, int64 row);
static void release_heldtuple(Tuplestorestate *state);
static void switch_to_readfile(Tuplestorestate *state);
static void undo_failed_put(Tuplestorestate *state);
static void forget_held_blocks(Tuplestorestate *state);
static void hold_block(Tuplestorestate *state, int ptr, int64 blk);
static void rest_position(Tuplestorestate *state, int ptr);
static void start_moving(Tuplestorestate *state, int ptr);
static void hold_pointers_at(Tuplestorestate *state, int current, int64 blk);
#ifdef USE_ASSERT_CHECKING
static void check_read_pointer_rows(Tuplestorestate *state);
#else
#define check_read_pointer_rows(state)	((void) 0)
#endif
static void create_tempfile(Tuplestorestate *state);
static void tuplestore_updatemax(Tuplestorestate *state);
static void *copytup_heap(Tuplestorestate *state, void *tup);
static void writetup_heap(Tuplestorestate *state, void *tup);
static int64 tuple_file_size(Tuplestorestate *state, void *tup);
static int64 dump_file_size(Tuplestorestate *state, void *tuple);
static void *readtup_heap(Tuplestorestate *state, unsigned int len);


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
	state->putstart = -1;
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
	state->readptrsinuse = 1;
	state->readptrsize = 8;		/* arbitrary */
	state->readptrs = palloc_array(TSReadPointer, state->readptrsize);

	state->readptrs[0].eflags = eflags;
	state->readptrs[0].eof_reached = false;
	state->readptrs[0].unused = false;
	state->readptrs[0].row = 0;
	state->readptrs[0].current = 0;
	state->readptrs[0].heldblk = -1;
	state->readptrs[0].idxheldblk = -1;
	state->writeblk = -1;
	state->idxwriteblk = -1;

	set_access(state);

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
 * tuplestore_use_stepping_stones
 *
 * 읽기가 점프해 가는 블록을 위해 임시 파일의 여분 버퍼를 남겨 두도록, 인접
 * 블록을 지나가는 걷기는 버퍼 둘에 머물게 한다; BufFileUseSteppingStones()
 * 참조.  위치로 행을 가져오는 호출자를 위한 것이며, 마크처럼 방금 읽어 지나온
 * 행으로 돌아오는 호출자를 위한 것은 아니다.
 */
void
tuplestore_use_stepping_stones(Tuplestorestate *state)
{
	state->use_stones = true;
	if (state->myfile)
		BufFileUseSteppingStones(state->myfile);
	if (state->idxfile)
		BufFileUseSteppingStones(state->idxfile);
}

/*
 * tuplestore_alloc_read_pointer - allocate another read pointer.
 *
 * Returns the pointer's index.
 *
 * The new pointer initially copies the position of read pointer 0.
 * 새 포인터는 자신만의 eflags를 가질 수 있지만, tuplestore에 데이터가
 * 하나라도 삽입되었다면 이 eflags가 요구 사항의 증가를 나타내서는 안 된다.
 * tuplestore_free_read_pointer()가 해제한 슬롯은 재사용된다.
 */
int
tuplestore_alloc_read_pointer(Tuplestorestate *state, int eflags)
{
	int			ptr;

	/* Check for possible increase of requirements */
	if (state->status != TSS_INMEM || state->tuples != 0)
	{
		if ((state->eflags | eflags) != state->eflags)
			elog(ERROR, "too late to require new tuplestore eflags");
	}

	/* 해제된 슬롯이 있으면 재사용하고, 없으면 자리를 하나 더 만든다 */
	ptr = state->readptrcount;
	if (state->readptrsinuse < state->readptrcount)
	{
		for (ptr = 1; ptr < state->readptrcount; ptr++)
		{
			if (state->readptrs[ptr].unused)
				break;
		}
	}
	if (ptr == state->readptrcount &&
		state->readptrcount >= state->readptrsize)
	{
		int			newcnt = state->readptrsize * 2;

		state->readptrs = repalloc_array(state->readptrs, TSReadPointer, newcnt);
		state->readptrsize = newcnt;
	}

	/* And set it up */
	state->readptrs[ptr] = state->readptrs[0];
	state->readptrs[ptr].eflags = eflags;
	state->readptrs[ptr].unused = false;

	/*
	 * In READFILE state the active read pointer's position is the temp file's
	 * seek point, not what is in its variables.  So if we copied the active
	 * pointer, we must update the new pointer's position with a tell().
	 */
	if (state->status == TSS_READFILE &&
		state->activeptr == 0 &&
		!state->readptrs[0].eof_reached)
		state->readptrs[ptr].pos = BufFileTellPos(state->myfile);

	state->eflags |= eflags;

	if (ptr == state->readptrcount)
		state->readptrcount++;
	state->readptrsinuse++;
	state->readptrs[ptr].heldblk = -1;
	state->readptrs[ptr].idxheldblk = -1;
	if (state->status != TSS_INMEM)
		hold_block(state, ptr,
				   state->status != TSS_READFILE || state->activeptr != 0 ?
				   state->readptrs[0].heldblk :
				   state->readptrs[0].eof_reached ? -1 :
				   BufFileRestBlock(state->myfile));

	return ptr;
}

/*
 * tuplestore_free_read_pointer - 다 쓴 읽기 포인터를 반납한다
 *
 * 그 슬롯은 블록을 점유하지 않으며 tuplestore_alloc_read_pointer()가
 * 재사용하기를 기다린다.  그것이 활성이면 0번 읽기 포인터가 활성이 된다.
 * 새 포인터가 0번 읽기 포인터를 복사하므로 0번 읽기 포인터는 해제할 수
 * 없다.  해제된 슬롯은 eflags를 유지하므로 전체 eflags는 그 슬롯이 재사용될
 * 때까지 바뀌지 않는다.  여기서 플래그를 없애면 그 플래그가 필요한 나중의
 * 할당이 실패하게 된다.
 */
void
tuplestore_free_read_pointer(Tuplestorestate *state, int ptr)
{
	TSReadPointer *readptr = &state->readptrs[ptr];

	Assert(ptr > 0 && ptr < state->readptrcount);
	Assert(!readptr->unused);

	if (ptr == state->activeptr)
		tuplestore_select_read_pointer(state, 0);

	hold_block(state, ptr, -1);
	readptr->eof_reached = true;
	readptr->unused = true;
	state->readptrsinuse--;

	check_read_pointer_rows(state);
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

	/* 메모리로 돌아갈 때 쓸 memtuples 배열, 실패할 수 있어 먼저 만든다 */
	if (state->memtuples == NULL)
		newtuples = MemoryContextAlloc(state->context->parent,
									   TUPLESTORE_INITIAL_MEMTUPSIZE *
									   sizeof(void *));

	/* update the maxSpace before doing any USEMEM/FREEMEM adjustments */
	tuplestore_updatemax(state);

	if (state->myfile)
		BufFileClose(state->myfile);
	state->myfile = NULL;
	end_idxfile(state);
	forget_held_blocks(state);
	state->putstart = -1;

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
		if (readptr->unused)
			continue;
		readptr->eof_reached = false;
		readptr->row = 0;
		readptr->current = 0;
	}
	set_access(state);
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
	end_idxfile(state);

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
	if (unlikely(state->readptrs[ptr].unused))
		elog(ERROR, "cannot use freed tuplestore read pointer %d", ptr);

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
				oldptr->pos = BufFileTellPos(state->myfile);
			rest_position(state, state->activeptr);

			/*
			 * We have to make the temp file's seek position equal to the
			 * logical position of the new read pointer.
			 * eof_reached 상태에서는 그것이 EOF이다.
			 */
			if (BufFileSeekPos(state->myfile,
							   readptr->eof_reached ?
							   BufFileSize(state->myfile) : readptr->pos,
							   SEEK_SET) != 0)
				ereport(ERROR,
						(errcode_for_file_access(),
						 errmsg("could not seek in tuplestore temporary file")));
			start_moving(state, ptr);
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

	UNDO_FAILED_PUT(state);

	oldcxt = MemoryContextSwitchTo(state->context);

	/*
	 * Form a MinimalTuple in working memory
	 */
	tuple = ExecCopySlotMinimalTuple(slot);
	USEMEM(state, GetMemoryChunkSpace(tuple));

	check_read_pointer_rows(state);
	state->put(state, tuple);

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

	UNDO_FAILED_PUT(state);

	oldcxt = MemoryContextSwitchTo(state->context);

	/*
	 * Copy the tuple.  (Must do this even in WRITEFILE case.  Note that
	 * COPYTUP includes USEMEM, so we needn't do that here.)
	 */
	tuple = COPYTUP(state, tuple);

	check_read_pointer_rows(state);
	state->put(state, tuple);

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

	UNDO_FAILED_PUT(state);

	oldcxt = MemoryContextSwitchTo(state->context);

	tuple = heap_form_minimal_tuple(tdesc, values, isnull, 0);
	USEMEM(state, GetMemoryChunkSpace(tuple));

	check_read_pointer_rows(state);
	state->put(state, tuple);

	MemoryContextSwitchTo(oldcxt);
}

/*
 * set_access - 저장소 상태에 맞는 put 함수와 get 함수를 고른다
 *
 * 상태가 바뀔 때마다 그 직후, 실패할 수 있는 일보다 먼저 불러, put과 get이
 * 상태를 검사하지 않게 한다.  put이 도중에 실패한 뒤에는 put_undo를 고른다.
 */
static void
set_access(Tuplestorestate *state)
{
	switch (state->status)
	{
		case TSS_INMEM:
			state->put = put_inmem;
			state->get = get_inmem;
			break;
		case TSS_WRITEFILE:
			state->put = put_writefile;
			state->get = get_writefile;
			break;
		case TSS_READFILE:
			state->put = put_readfile;
			state->get = state->idxfile ? get_readfile_index : get_readfile;
			break;
	}
	if (PUT_FAILED(state))
		state->put = put_undo;
}

/*
 * put_inmem - 튜플을 배열에 넣거나, 저장소를 파일로 덤프한다
 */
static void
put_inmem(Tuplestorestate *state, void *tuple)
{
	TSReadPointer *readptr;
	int			i;

	/*
	 * 필요에 따라 배열을 키운다.  빈 슬롯이 하나 남아
	 * 있을 때 시도하며, 키우지 못하면 튜플을 배열에 넣지
	 * 않고 테이프 기반 동작으로 전환한다.
	 */
	if (unlikely(state->memtupcount >= state->memtupsize - 1))
	{
		state->put = put_undo;
		state->puttuple = tuple;
		(void) grow_memtuples(state);
		state->puttuple = NULL;
		state->put = put_inmem;
		Assert(state->memtupcount < state->memtupsize);
	}

	/* 넣고도 슬롯과 메모리가 남으면 튜플을 배열에 넣는다 */
	if (likely(state->memtupcount + 1 < state->memtupsize && !LACKMEM(state)))
	{
		state->memtuples[state->memtupcount++] = tuple;
		state->tuples++;

		/* 필요하면 읽기 포인터를 갱신한다; 위 API 명세 참조 */
		readptr = state->readptrs;
		for (i = 0; i < state->readptrcount; readptr++, i++)
		{
			if (readptr->eof_reached && !readptr->unused &&
				i != state->activeptr)
			{
				readptr->eof_reached = false;
				readptr->row = state->tuples - 1;
				readptr->current = state->memtupcount - 1;
			}
		}
		return;
	}

	/*
	 * 여유가 없으니 테이프 기반 동작으로 전환한다.  먼저 덤프
	 * 전체와 튜플을 temp_file_limit과 대조한다.  그래야 한도를
	 * 넘어도 튜플만 거부되고 저장소는 파일 없이 메모리에
	 * 남는다.  이 계산에는 버퍼에 남을 바이트도 넣는다.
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

	/* 그다음 파일; 거기서 실패해도 저장소는 원래대로 남는다 */
	state->put = put_undo;
	if (state->myfile == NULL)
	{
		state->puttuple = tuple;
		create_tempfile(state);
		state->puttuple = NULL;
	}

	forget_held_blocks(state);

	/*
	 * Update the maximum space used before dumping the tuples.  It's possible
	 * that more space will be used by the tuples in memory than the space
	 * that will be used on disk.
	 */
	tuplestore_updatemax(state);

	/*
	 * 도중에 실패한 덤프는 튜플을 다음 put이 해제하도록
	 * 남긴다.  그때 undo_failed_put()이 그 튜플 없이 덤프를
	 * 마치기 때문이다.  get도 get_writefile()을 거쳐 덤프를
	 * 마친다.
	 */
	state->puttuple = tuple;
	begin_idxfile(state);
	state->status = TSS_WRITEFILE;
	set_access(state);
	dumptuples(state);
	state->puttuple = NULL;
	set_access(state);

	/* 이제 튜플을 파일 상태에서처럼 쓴다 */
	put_writefile(state, tuple);
}

/*
 * put_writefile - 파일 끝에 튜플을 쓴다
 */
static void
put_writefile(Tuplestorestate *state, void *tuple)
{
	TSReadPointer *readptr;
	int			i;
	int64		start;

	/* 실패한 put은 put 함수들이 이번 put 전에 되돌렸다 */
	Assert(!PUT_FAILED(state));

	/*
	 * 튜플을 먼저 쓰고, 모두 쓰일 때까지 다른 것은 아무것도
	 * 바꾸지 않는다.  그래야 실패한 쓰기를 파일을 시작
	 * 위치로 잘라내서 되돌릴 수 있다.
	 */
	state->put = put_undo;
	start = BufFileTellPos(state->myfile);
	state->putstart = start;
	state->puttuple = tuple;
	WRITETUP(state, tuple);
	state->puttuple = NULL;

	if (state->idxfile)
		append_tuple_end(state, state->tuples, BufFileTellPos(state->myfile));

	/* 필요하면 읽기 포인터를 갱신한다; 위 API 명세 참조 */
	readptr = state->readptrs;
	for (i = 0; i < state->readptrcount; readptr++, i++)
	{
		if (readptr->eof_reached && !readptr->unused &&
			i != state->activeptr)
		{
			readptr->eof_reached = false;
			readptr->row = state->tuples;
			readptr->pos = start;
			hold_block(state, i, BufFilePosBlock(start));
		}
	}

	state->tuples++;
	state->putstart = -1;
	state->put = put_writefile;
}

/*
 * put_readfile - 읽기에서 쓰기로 바꾼 뒤 튜플을 쓴다
 */
static void
put_readfile(Tuplestorestate *state, void *tuple)
{
	if (!state->readptrs[state->activeptr].eof_reached)
		state->readptrs[state->activeptr].pos = BufFileTellPos(state->myfile);
	rest_position(state, state->activeptr);
	if (BufFileSeekPos(state->myfile, BufFileSize(state->myfile),
					   SEEK_SET) != 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not seek in tuplestore temporary file")));
	start_moving(state, -1);
	state->status = TSS_WRITEFILE;
	set_access(state);
	put_writefile(state, tuple);
}

/*
 * put_undo - 실패했을 수 있는 put을 표시한다
 *
 * put 진입점들은 튜플을 만들기 전에 실패한 put을 되돌리므로, 이 함수는 불릴
 * 일이 없다.  불리더라도 되돌린 뒤 put한다.
 */
static void
put_undo(Tuplestorestate *state, void *tuple)
{
	undo_failed_put(state);
	state->put(state, tuple);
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
static inline void *
tuplestore_gettuple(Tuplestorestate *state, bool forward,
					bool *should_free)
{
	Assert(forward ||
		   (state->readptrs[state->activeptr].eflags & EXEC_FLAG_BACKWARD));
	check_read_pointer_rows(state);

	return state->get(state, forward, should_free);
}

/*
 * get_inmem - 배열에서 튜플을 가져온다
 */
static void *
get_inmem(Tuplestorestate *state, bool forward, bool *should_free)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];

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

	/*
	 * if all tuples are fetched already then we return last tuple, else tuple
	 * before last returned.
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
		readptr->row--;			/* last returned tuple */
		readptr->current--;
	}
	if (readptr->current <= state->memtupdeleted)
	{
		Assert(state->rowstrimmed == 0);
		return NULL;
	}
	return state->memtuples[readptr->current - 1];
}

/*
 * get_writefile - 쓰기에서 읽기로 바꾼 뒤 튜플을 가져온다
 */
static void *
get_writefile(Tuplestorestate *state, bool forward, bool *should_free)
{
	/* Skip state change if we'll just return NULL */
	if (forward && state->readptrs[state->activeptr].eof_reached)
		return NULL;
	switch_to_readfile(state);
	return state->get(state, forward, should_free);
}

/*
 * get_readfile - 색인이 없는 파일에서 다음 튜플을 가져온다
 *
 * 그런 저장소는 역방향으로 읽을 수 없고, 튜플마다 앞에 길이 워드가 있다.
 */
static void *
get_readfile(Tuplestorestate *state, bool forward, bool *should_free)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];
	unsigned int tuplen;
	void	   *tup;

	Assert(forward);
	*should_free = true;

	/*
	 * 튜플을 다 읽을 때까지 EOF에 머물러, 읽기가 도중에 실패해도
	 * 이후의 읽기가 믿을 위치를 남기지 않게 한다.
	 */
	if (readptr->eof_reached)
		return NULL;
	readptr->eof_reached = true;
	if (readptr->row >= state->tuples)
		return NULL;
	BufFileReadExact(state->myfile, &tuplen, sizeof(tuplen));
	tup = READTUP(state, tuplen);
	readptr->eof_reached = false;
	readptr->row++;
	return tup;
}

/*
 * get_readfile_index - 색인이 있는 파일에서 튜플을 가져온다
 */
static void *
get_readfile_index(Tuplestorestate *state, bool forward, bool *should_free)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];
	void	   *tup;
	int64		newrow;
	int64		ext[2];

	*should_free = true;
	if (forward)
	{
		/* get_readfile()과 같지만 길이는 색인에서 얻는다 */
		if (readptr->eof_reached)
			return NULL;
		readptr->eof_reached = true;
		if (readptr->row >= state->tuples)
			return NULL;
		tup = READTUP(state, (unsigned int)
					  (lookup_tuple_pos(state, readptr->row + 1) -
					   BufFileTellPos(state->myfile)));
		readptr->eof_reached = false;
		readptr->row++;
		return tup;
	}

	/*
	 * Backward.
	 *
	 * 모든 튜플을 이미 가져왔으면 마지막 튜플을, 그렇지 않으면
	 * 마지막으로 반환한 튜플을 거슬러 넘어가 그 앞 튜플을 반환한다.
	 * 위치는 반환한 튜플 바로 뒤인 행 readptr->row의 시작에 머문다.
	 * 정방향 읽기처럼, 튜플을 다 읽을 때까지 EOF에 머문다.
	 */
	if (readptr->eof_reached)
		newrow = state->tuples;
	else if (readptr->row > state->idxbase)
		newrow = readptr->row - 1;
	else
		newrow = readptr->row;

	if (newrow <= state->idxbase)
	{
		Assert(state->rowstrimmed == 0);
		seek_data(state, lookup_tuple_pos(state, state->rowstrimmed));
		readptr->eof_reached = false;
		readptr->row = state->rowstrimmed;
		return NULL;
	}
	readptr->eof_reached = true;

	/* 색인을 한 번 읽어 튜플의 양 끝을 얻는다 */
	if (BufFileSeekPos(state->idxfile,
					   (newrow - 1 - state->idxbase) * (int64) sizeof(int64),
					   SEEK_SET) != 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not seek in tuplestore index file")));
	BufFileReadExact(state->idxfile, ext, sizeof(ext));

	/*
	 * 튜플의 마지막 블록을 먼저 건드린다.  이 튜플 다음 행을 방금 그 블록에서
	 * 읽었으며, 그 블록은 가장 최근에 사용된 버퍼가 되어 이 읽기가 버퍼를
	 * 가져가는 블록들보다 오래 남는다.
	 */
	if ((ext[1] - 1) / BLCKSZ != ext[0] / BLCKSZ)
	{
		char		byte;

		seek_data(state, ext[1] - 1);
		BufFileReadExact(state->myfile, &byte, 1);
	}
	seek_data(state, ext[0]);
	tup = READTUP(state, (unsigned int) (ext[1] - ext[0]));
	readptr->eof_reached = false;
	readptr->row = newrow;
	return tup;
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
			if (state->idxfile == NULL)
				return seek_forward(state, row);

			/* 모든 행의 위치와 끝의 위치가 색인에 있다 */
			if (row > state->tuples)
			{
				seek_data(state, lookup_tuple_pos(state, state->tuples));
				readptr->row = state->tuples;
				readptr->eof_reached = true;
				return true;
			}
			seek_data(state, lookup_tuple_pos(state, row));
			readptr->eof_reached = false;
			readptr->row = row;
			return true;

		default:
			elog(ERROR, "invalid tuplestore state");
			return false;		/* keep compiler quiet */
	}
}

/*
 * dumptuples - remove tuples from memory and write to tape
 *
 * 부수 효과로, 각 읽기 포인터의 위치를 "current" 형식에서 파일 위치 형식으로
 * 변환해야 한다.  단 eof_reached 포인터는 상태를 바꿀 필요가 없다.  또한
 * 색인 파일이 있으면 모든 행의 색인 항목을 쓴다.
 */
static void
dumptuples(Tuplestorestate *state)
{
	/* memtuples[0]의 절대 행 번호, tuplestore_seek에서와 같다 */
	int64		base = state->tuples - state->memtupcount;
	int			nextcur;
	int			i;

	/* Writing to the file invalidates slots anyway, so drop any held tuple */
	release_heldtuple(state);

	/*
	 * 읽기 포인터가 있는 다음 행.  포인터들은 모든 행이 아니라 그 행에서만
	 * 훑는다.  그때까지는 첫 행이 그 자리를 대신한다.
	 */
	nextcur = state->memtupdeleted;
	for (i = state->memtupdeleted;; i++)
	{
		int64		pos = BufFileTellPos(state->myfile);
		TSReadPointer *readptr = state->readptrs;
		int64		blk = BufFileTellBlock(state->myfile);
		bool		here = false;

		if (i == nextcur)
		{
			nextcur = PG_INT32_MAX;
			for (int j = 0; j < state->readptrcount; readptr++, j++)
			{
				if (readptr->eof_reached)
					continue;
				if (readptr->current == i)
				{
					readptr->pos = pos;
					here = true;
				}
				else if (readptr->current > i)
					nextcur = Min(nextcur, readptr->current);
			}
		}
		if (i >= state->memtupcount)
		{
			if (here)
				hold_pointers_at(state, i, blk);
			break;
		}

		/* 실패한 쓰기를 되돌릴 수 있도록 행이 시작되는 곳을 적어 둔다 */
		state->putstart = pos;
		WRITETUP(state, state->memtuples[i]);
		state->putstart = -1;

		/* 이제 블록이 버퍼에 들 수 있으므로 이 행의 포인터들이 점유한다 */
		if (here)
			hold_pointers_at(state, i, blk);

		/*
		 * Increase memtupdeleted to track the fact that we just deleted that
		 * tuple.  Think not to remove this on the grounds that we'll reset
		 * memtupdeleted to zero below.  나중의 WRITETUP이 (예: 디스크 공간
		 * 부족으로) 실패하면 그 지점에 도달하지 못할 수 있다.  그 경우
		 * undo_failed_put()이 memtupdeleted부터 덤프를 이어 간다.
		 */
		state->memtupdeleted++;

		if (state->idxfile)
			append_tuple_end(state, base + i, BufFileTellPos(state->myfile));
	}
	/* Now we can reset memtupdeleted along with memtupcount */
	state->memtupdeleted = 0;
	state->memtupcount = 0;

	/* 파일 상태에는 memtuples가 필요 없다 */
	FREEMEM(state, GetMemoryChunkSpace(state->memtuples));
	pfree(state->memtuples);
	state->memtuples = NULL;
	state->memtupsize = 0;
}

/*
 * begin_idxfile - 스필(spill) 시점에 첫 행의 위치를 담은 색인 파일을 만든다
 *
 * 데이터 파일처럼 BufFile 자체의 버퍼를 가지며, 데이터 파일에
 * 징검다리(stepping stones)가 있으면 그것도 가진다.  그리고 쉬고 있는 각
 * 위치는 자기 행의 항목이 든 블록을 점유한다; hold_block() 참조.
 */
static void
begin_idxfile(Tuplestorestate *state)
{
	ResourceOwner oldowner = CurrentResourceOwner;
	MemoryContext oldcxt;
	int64		first = BufFileTellPos(state->myfile);

	Assert(state->idxfile == NULL);
	state->idxbase = state->rowstrimmed;
	state->idxentries = 0;
	/* 역방향 읽기가 없으면 데이터 파일의 길이 워드로 충분하다 */
	if (!(state->eflags & EXEC_FLAG_BACKWARD))
		return;
	CurrentResourceOwner = state->resowner;
	oldcxt = MemoryContextSwitchTo(state->context->parent);
	state->idxfile = BufFileCreateTemp(state->interXact);
	if (state->use_stones)
		BufFileUseSteppingStones(state->idxfile);
	MemoryContextSwitchTo(oldcxt);
	CurrentResourceOwner = oldowner;

	BufFileWrite(state->idxfile, &first, sizeof(first));
	state->idxentries = 1;
}

/*
 * end_idxfile - 색인 파일을 닫는다
 */
static void
end_idxfile(Tuplestorestate *state)
{
	if (state->idxfile)
		BufFileClose(state->idxfile);
	state->idxfile = NULL;
}

/*
 * append_tuple_end - 행 'row'가 데이터 파일 위치 'end'에서 끝나고, 다음 행이
 * 거기서 시작함을 기록한다
 */
static void
append_tuple_end(Tuplestorestate *state, int64 row, int64 end)
{
	if (BufFileSeekPos(state->idxfile,
					   (row + 1 - state->idxbase) * (int64) sizeof(int64),
					   SEEK_SET) != 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not seek in tuplestore index file")));
	BufFileWrite(state->idxfile, &end, sizeof(end));
	state->idxentries = row + 2 - state->idxbase;
}

/*
 * lookup_tuple_pos - 행 'row'의 데이터 파일 위치, state->tuples에 대해서는
 * 파일 끝의 위치
 */
static int64
lookup_tuple_pos(Tuplestorestate *state, int64 row)
{
	int64		pos;

	Assert(row >= state->idxbase && row <= state->tuples);
	if (BufFileSeekPos(state->idxfile,
					   (row - state->idxbase) * (int64) sizeof(int64),
					   SEEK_SET) != 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not seek in tuplestore index file")));
	BufFileReadExact(state->idxfile, &pos, sizeof(pos));
	return pos;
}

/*
 * seek_forward - 색인 파일이 없는 저장소의 tuplestore_seek(); 사이의 행들을
 * 길이 워드로 건너간다
 *
 * 읽기처럼, 끝날 때까지 EOF에 머문다.
 */
static bool
seek_forward(Tuplestorestate *state, int64 row)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];
	int64		currow = readptr->row;

	Assert(!readptr->eof_reached && row > currow);
	readptr->eof_reached = true;
	while (currow < Min(row, state->tuples))
	{
		unsigned int tuplen;

		BufFileReadExact(state->myfile, &tuplen, sizeof(tuplen));
		if (BufFileSeekPos(state->myfile, tuplen, SEEK_CUR) != 0)
			ereport(ERROR,
					(errcode_for_file_access(),
					 errmsg("could not seek in tuplestore temporary file")));
		currow++;
		readptr->row = currow;
		CHECK_FOR_INTERRUPTS();
	}
	if (row <= state->tuples)
		readptr->eof_reached = false;
	return true;
}

/*
 * seek_data - 데이터 파일의 위치를 옮긴다
 */
static void
seek_data(Tuplestorestate *state, int64 pos)
{
	if (BufFileSeekPos(state->myfile, pos, SEEK_SET) != 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not seek in tuplestore temporary file")));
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
 * 활성 읽기 포인터의 위치가 끝이 아니면 그 위치로 seek한다.
 */
static void
switch_to_readfile(Tuplestorestate *state)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];

	Assert(state->status == TSS_WRITEFILE);
	if (unlikely(PUT_FAILED(state)))
		undo_failed_put(state);
	rest_position(state, -1);
	if (!readptr->eof_reached)
		if (BufFileSeekPos(state->myfile, readptr->pos, SEEK_SET) != 0)
			ereport(ERROR,
					(errcode_for_file_access(),
					 errmsg("could not seek in tuplestore temporary file")));
	start_moving(state, state->activeptr);
	state->status = TSS_READFILE;
	set_access(state);
}

/*
 * undo_failed_put - 저장소를 실패한 put 이전 상태로 둔다
 *
 * 실패한 put의 튜플은 저장소에 추가된 적이 없으므로 여기서 해제한다.  실패한
 * 쓰기는 파일을 putstart까지 잘라내서 되돌린다.  put은 그 밖의 것을 아무것도
 * 바꾸지 않았기 때문이다(put_writefile() 참조).  도중에 실패한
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
	{
		/* 덤프한 것은 없지만, 색인 파일은 만들어졌을 수 있다 */
		end_idxfile(state);
		set_access(state);
		return;
	}
	if (state->putstart >= 0)
	{
		/* 파일의 위치도 그곳으로 되돌아간다 */
		BufFileTruncatePos(state->myfile, state->putstart);
		Assert(BufFileTellPos(state->myfile) == state->putstart);
		state->putstart = -1;
	}

	/* 끝까지 쓰인 행에도 그 행을 끝내는 항목은 아직 없을 수 있다 */
	{
		int64		nextrow = state->tuples - state->memtupcount +
			state->memtupdeleted;

		if (state->idxfile &&
			state->idxentries < nextrow - state->idxbase + 1)
			append_tuple_end(state, nextrow - 1,
							 BufFileTellPos(state->myfile));
	}
	if (state->memtuples != NULL)
		dumptuples(state);
	set_access(state);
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
			/* 덤프가 current로 pos를 설정하므로, 실패한 덤프를 먼저 마친다 */
			if (unlikely(PUT_FAILED(state)))
				undo_failed_put(state);
			readptr->eof_reached = false;
			readptr->row = 0;
			readptr->pos = 0;
			hold_block(state, state->activeptr, 0);
			break;
		case TSS_READFILE:
			/* 읽기처럼, seek이 끝날 때까지 EOF에 머문다 */
			readptr->eof_reached = true;
			if (BufFileSeekPos(state->myfile, 0, SEEK_SET) != 0)
				ereport(ERROR,
						(errcode_for_file_access(),
						 errmsg("could not seek in tuplestore temporary file")));
			readptr->eof_reached = false;
			readptr->row = 0;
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
	int64		diheld;

	Assert(srcptr >= 0 && srcptr < state->readptrcount);
	Assert(destptr >= 0 && destptr < state->readptrcount);
	if (unlikely(sptr->unused || dptr->unused))
		elog(ERROR, "cannot use freed tuplestore read pointer %d",
			 sptr->unused ? srcptr : destptr);

	/* Assigning to self is a no-op */
	if (srcptr == destptr)
		return;

	check_read_pointer_rows(state);

	/* dptr 자신의 점유를 유지한다; 아래의 hold_block()이 그것을 풀어야 한다 */
	dheld = dptr->heldblk;
	diheld = dptr->idxheldblk;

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
	dptr->idxheldblk = diheld;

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
				/* 읽기처럼, seek이 끝날 때까지 EOF에 머문다 */
				bool		eof = dptr->eof_reached;

				dptr->eof_reached = true;
				if (BufFileSeekPos(state->myfile,
								   eof ? BufFileSize(state->myfile) : dptr->pos,
								   SEEK_SET) != 0)
					ereport(ERROR,
							(errcode_for_file_access(),
							 errmsg("could not seek in tuplestore temporary file")));
				dptr->eof_reached = eof;
			}
			else if (srcptr == state->activeptr)
			{
				if (!dptr->eof_reached)
					dptr->pos = BufFileTellPos(state->myfile);
			}
			break;
		default:
			elog(ERROR, "invalid tuplestore state");
			break;
	}
	/* dptr의 새 블록을 점유한다; 움직이는 위치라면 아무것도 점유하지 않는다 */
	if (state->status == TSS_READFILE && destptr == state->activeptr)
		hold_block(state, destptr, -1);
	else if (state->status == TSS_READFILE && srcptr == state->activeptr)
		hold_block(state, destptr, dptr->eof_reached ? -1 :
				   BufFileRestBlock(state->myfile));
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

	int			inuse = 0;

	if (state->status == TSS_INMEM)
		Assert(base == state->rowstrimmed - state->memtupdeleted);

	for (int i = 0; i < state->readptrcount; i++)
	{
		if (!state->readptrs[i].unused)
			inuse++;
	}
	Assert(inuse == state->readptrsinuse);

	for (int i = 0; i < state->readptrcount; i++)
	{
		TSReadPointer *readptr = &state->readptrs[i];

		Assert(readptr->eof_reached || !readptr->unused);
		if (readptr->eof_reached)
			continue;			/* row is not valid in eof_reached state */
		/* row mustn't be before oldest tuple, nor beyond the EOF point */
		Assert(readptr->row >= state->rowstrimmed &&
			   readptr->row <= state->tuples);
		if (state->status == TSS_INMEM)
			Assert(readptr->row == base + readptr->current);
		/* in the file states there's no equivalently simple check */
	}

	/*
	 * 움직이는 위치와 EOF에 있는 포인터는 블록을 점유하지 않고, BufFile은
	 * 나머지 위치의 점유를 가진다; hold_block() 참조.
	 */
	if (state->status != TSS_READFILE)
		Assert(state->writeblk == -1);
	if (state->status == TSS_READFILE)
		Assert(state->readptrs[state->activeptr].heldblk == -1);
	if (state->myfile != NULL)
	{
		int			nholds = state->writeblk >= 0 ? 1 : 0;

		for (int i = 0; i < state->readptrcount; i++)
		{
			TSReadPointer *readptr = &state->readptrs[i];

			if (readptr->heldblk < 0)
				continue;
			Assert(!readptr->eof_reached && state->status != TSS_INMEM);
			nholds++;
		}
		Assert(nholds == BufFileCountHolds(state->myfile, -1));
	}
}
#endif

/*
 * create_tempfile - 저장소를 덤프할 임시 파일을 만든다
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
	if (state->use_stones)
		BufFileUseSteppingStones(state->myfile);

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
							  BufFileSize(state->myfile) +
							  (state->idxfile ? BufFileSize(state->idxfile) : 0));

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
 * 읽기 위치와 쓰기 위치의 블록 점유
 */

/*
 * forget_held_blocks - 위치들의 점유를 지운다
 *
 * 점유는 옛 파일과 함께 사라졌거나, 새 파일에는 아직 없다.
 */
static void
forget_held_blocks(Tuplestorestate *state)
{
	for (int i = 0; i < state->readptrcount; i++)
	{
		state->readptrs[i].heldblk = -1;
		state->readptrs[i].idxheldblk = -1;
	}
	state->writeblk = -1;
	state->idxwriteblk = -1;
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
 * BufFile은 점유된 블록의 버퍼를 결코 재사용하지 않으므로, 위치가 다시 움직일
 * 때 그 블록이 거기 있다.  'blk'가 -1이거나 버퍼에 없는 블록이면 아무것도
 * 점유하지 않는다.
 *
 * 파일에서는 한 번에 한 위치만 움직인다: WRITEFILE 상태에서는 쓰기 쪽,
 * READFILE 상태에서는 활성 읽기 포인터.  그 위치는 블록을 점유하지
 * 않는다(BufFileStartWalk() 참조).  다른 위치는 모두 쉬면서 멈춘 블록을
 * 점유하되, EOF에 있는 읽기 포인터는 아무것도 점유하지 않는다.
 */
static void
hold_block(Tuplestorestate *state, int ptr, int64 blk)
{
	int64	   *held = ptr >= 0 ? &state->readptrs[ptr].heldblk : &state->writeblk;

	Assert(ptr < 0 || blk < 0 || !state->readptrs[ptr].unused);

	/* 위치가 있는 행의 색인 블록은 그 데이터 블록과 함께 간다 */
	if (state->idxfile)
	{
		int64	   *iheld = ptr >= 0 ? &state->readptrs[ptr].idxheldblk :
			&state->idxwriteblk;
		int64		iblk = -1;

		if (blk >= 0)
			iblk = ((ptr >= 0 ? state->readptrs[ptr].row : state->tuples) -
					state->idxbase) * (int64) sizeof(int64) / BLCKSZ;
		if (*iheld != iblk)
		{
			if (*iheld >= 0)
				BufFileUnholdBlock(state->idxfile, *iheld);
			*iheld = iblk >= 0 && BufFileHoldBlock(state->idxfile, iblk) ?
				iblk : -1;
		}
	}

	if (*held == blk)
		return;
	if (*held >= 0)
		BufFileUnholdBlock(state->myfile, *held);
	*held = blk >= 0 && BufFileHoldBlock(state->myfile, blk) ? blk : -1;
}

/*
 * rest_position - 읽기 포인터 'ptr'(-1이면 쓰기 쪽)이 파일의 현재 위치에서
 * 움직임을 멈추고 그 블록을 점유한다
 */
static void
rest_position(Tuplestorestate *state, int ptr)
{
	bool		eof = ptr >= 0 && state->readptrs[ptr].eof_reached;

	hold_block(state, ptr, eof ? -1 : BufFileRestBlock(state->myfile));
}

/*
 * start_moving - 읽기 포인터 'ptr'(-1이면 쓰기 쪽)이, 호출자가 seek해 둔
 * 파일의 현재 위치에서 움직이기 시작한다
 *
 * 자신의 점유를 내놓고, 그 블록이 자기 걷기의 첫 블록이 된다.
 */
static void
start_moving(Tuplestorestate *state, int ptr)
{
	int64	   *held = ptr >= 0 ? &state->readptrs[ptr].heldblk : &state->writeblk;
	int64		blk = *held;

	if (blk >= 0)
		BufFileUnholdBlock(state->myfile, blk);
	*held = -1;
	BufFileStartWalk(state->myfile, blk);

	if (state->idxfile)
	{
		int64	   *iheld = ptr >= 0 ? &state->readptrs[ptr].idxheldblk :
			&state->idxwriteblk;

		if (*iheld >= 0)
			BufFileUnholdBlock(state->idxfile, *iheld);
		BufFileStartWalk(state->idxfile, *iheld);
		*iheld = -1;
	}
}


/*
 * Routines specialized for HeapTuple case
 *
 * The stored form is actually a MinimalTuple, but for largely historical
 * reasons we allow COPYTUP to work from a HeapTuple.
 *
 * 튜플 본체만 쓴다; t_len은 저장하지 않는다.  길이는 색인 파일이나 본체
 * 앞의 길이 워드에서 얻고 readtup_heap()이 t_len을 다시 설정하기 때문이다.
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

	unsigned int tuplen = tuple->t_len - MINIMAL_TUPLE_DATA_OFFSET;

	/* 본체; 길이는 색인이나 앞의 길이 워드에서 얻는다 */
	if (state->idxfile == NULL)
		BufFileWrite(state->myfile, &tuplen, sizeof(tuplen));
	BufFileWrite(state->myfile, (char *) tuple + MINIMAL_TUPLE_DATA_OFFSET,
				 tuplen);

	FREEMEM(state, GetMemoryChunkSpace(tuple));
	heap_free_minimal_tuple(tuple);
}

/*
 * tuple_file_size - 튜플이 파일들에서 차지하는 바이트 수: 데이터 파일의
 * 본체와 색인 파일의 항목, 색인 파일이 없으면 길이 워드
 */
static int64
tuple_file_size(Tuplestorestate *state, void *tup)
{
	MinimalTuple tuple = (MinimalTuple) tup;

	return tuple->t_len - MINIMAL_TUPLE_DATA_OFFSET +
		((state->eflags & EXEC_FLAG_BACKWARD) ? sizeof(int64) :
		 sizeof(unsigned int));
}

/*
 * dump_file_size - 메모리에 있는 행들에 대해 dumptuples()가 쓰고, 이어서
 * 파일 상태에서 'tuple'의 put이 쓸 바이트 수, 색인의 첫 항목 포함
 */
static int64
dump_file_size(Tuplestorestate *state, void *tuple)
{
	int64		total = tuple_file_size(state, tuple) +
		((state->eflags & EXEC_FLAG_BACKWARD) ? sizeof(int64) : 0);

	Assert(state->writetup == writetup_heap);
	for (int i = state->memtupdeleted; i < state->memtupcount; i++)
		total += tuple_file_size(state, state->memtuples[i]);
	return total;
}

/*
 * readtup_heap - 데이터 파일의 위치에서 'len' 바이트의 튜플 본체를 읽는다
 */
static void *
readtup_heap(Tuplestorestate *state, unsigned int len)
{
	unsigned int tuplen = len + MINIMAL_TUPLE_DATA_OFFSET;
	MinimalTuple tuple = (MinimalTuple) palloc(tuplen);

	tuple->t_len = tuplen;
	BufFileReadExact(state->myfile, (char *) tuple + MINIMAL_TUPLE_DATA_OFFSET,
					 len);
	return tuple;
}
