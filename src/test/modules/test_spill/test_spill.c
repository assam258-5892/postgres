/*--------------------------------------------------------------------------
 *
 * test_spill.c
 *		임시 파일로 넘치는 코드인 BufFile과 tuplestore에 대한 스트레스
 *		테스트와 의미 검사.
 *
 * test_spill_buffile_stress()는 무작위 동작으로 BufFile을 구동하고, 모든
 * 결과를 메모리 내 모델과 대조해 검사한다.
 *
 * test_spill_buffile_semantics()는 고정된 BufFile 케이스를 검사하고, 각
 * 케이스가 성립하는지 보고한다.
 *
 * test_spill_tuplestore_stress()는 같은 무작위 호출을 메모리에 머무는
 * tuplestore와 넘치는 tuplestore에 적용하고, 모든 결과가 일치하는지
 * 검사한다.
 *
 * test_spill_tuplestore_failed_put()은 temp_file_limit에 걸려 put이 실패한
 * 뒤에도 tuplestore를 계속 사용할 수 있는지 검사한다.
 *
 * test_spill_tuplestore_buffers()는 넘친 tuplestore의 파일이 유지하고 쓰는
 * 버퍼에 대한 고정된 케이스를 검사하고, 각 케이스가 성립하는지 보고한다.
 *
 * Copyright (c) 2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *		src/test/modules/test_spill/test_spill.c
 *
 *--------------------------------------------------------------------------
 */
#include "postgres.h"

#include <fcntl.h>

#include "access/tupdesc.h"
#include "access/xact.h"
#include "catalog/pg_type.h"
#include "common/pg_prng.h"
#include "executor/executor.h"
#include "executor/instrument.h"
#include "executor/tuptable.h"
#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "storage/buffile.h"
#include "storage/fileset.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/memutils.h"
#include "utils/resowner.h"
#include "utils/tuplestore.h"
#include "varatt.h"

PG_MODULE_MAGIC;

/* BufFile의 세그먼트 크기, buffile.c의 MAX_PHYSICAL_FILESIZE */
#define SEGSIZE		((int64) 0x40000000)

/* 스트레스 테스트가 다루는 영역 */
#define WINDOW		((int64) 4 * 1024 * 1024)
#define MAXIO		((int64) 5 * BLCKSZ)

#define FSNAME		"stress"

typedef struct Stress
{
	int			kind;			/* 0 임시, 1 fileset */
	BufFile    *f;
	FileSet		fs;

	/* 모델: base 아래 바이트는 pattern_byte()를 따르고, window는 저장된다 */
	int64		base;
	uint8	   *data;
	int64		size;
	int64		pos;
	bool		readonly;
	bool		fixedbufs;		/* 시작할 때의 버퍼 수를 유지한다 */

	pg_prng_state rng;
	int			opno;
	char		lastop[128];
	uint8	   *wbuf;
	uint8	   *rbuf;
} Stress;

/* 내용이 위치에 따라 달라지므로, 잘못 놓인 데이터가 드러난다 */
static inline uint8
pattern_byte(uint32 seed, int64 p)
{
	return (uint8) (seed * 131 + p * 7 + (p >> 9) + (p >> 30) * 13);
}

static inline uint8
m_byte(Stress *s, int64 p)
{
	return p < s->base ? pattern_byte(0, p) : s->data[p - s->base];
}

static int64
rnd(Stress *s, int64 lo, int64 hi)
{
	if (hi <= lo)
		return lo;
	return lo + (int64) pg_prng_uint64_range(&s->rng, 0, hi - lo);
}

static int64
rnd_len(Stress *s, int64 maxlen)
{
	int64		l;

	switch (rnd(s, 0, 9))
	{
		case 0:
			l = rnd(s, 1, 16);
			break;
		case 1:
			l = BLCKSZ - 1;
			break;
		case 2:
			l = BLCKSZ;
			break;
		case 3:
			l = BLCKSZ + 1;
			break;
		case 4:
			l = 2 * BLCKSZ;
			break;
		case 5:
			l = rnd(s, 1, 300);
			break;
		case 6:
			l = rnd(s, 2 * BLCKSZ + 1, MAXIO);
			break;
		default:
			l = rnd(s, 0, MAXIO);
	}
	return Max(0, Min(l, maxlen));
}

/* window 안의 위치로, 경계나 현재 위치 근처일 때가 많다 */
static int64
rnd_pos(Stress *s)
{
	int64		hi = s->size;
	int64		p;

	switch (rnd(s, 0, 5))
	{
		case 0:
			p = (rnd(s, s->base, hi) / BLCKSZ) * BLCKSZ + rnd(s, -2, 2);
			break;
		case 1:
			p = SEGSIZE + rnd(s, -BLCKSZ, BLCKSZ);
			break;
		case 2:
			p = s->pos + rnd(s, -BLCKSZ, BLCKSZ);
			break;
		default:
			p = rnd(s, s->base, hi);
	}
	return Max(s->base, Min(p, hi));
}

/* opno와 lastop을 가진 어떤 구조체에도 동작한다 */
#define FAIL(s, ...) \
	ereport(ERROR, \
			(errmsg_internal("op %d (%s) failed", (s)->opno, (s)->lastop), \
			 errdetail_internal(__VA_ARGS__)))

static void
do_seek(Stress *s, int64 target)
{
	if (BufFileSeek(s->f, (int) (target / SEGSIZE), (pgoff_t) (target % SEGSIZE),
					SEEK_SET) != 0)
		FAIL(s, "seek to " INT64_FORMAT " failed", target);
	s->pos = target;
}

static void
write_len(Stress *s, int64 len)
{
	uint32		seed = (uint32) rnd(s, 1, 1000000);

	snprintf(s->lastop, sizeof(s->lastop), "write " INT64_FORMAT " at " INT64_FORMAT,
			 len, s->pos);
	for (int64 i = 0; i < len; i++)
		s->wbuf[i] = s->data[s->pos + i - s->base] = pattern_byte(seed, s->pos + i);
	BufFileWrite(s->f, s->wbuf, len);
	s->pos += len;
	/* 끝을 넘어 아무것도 쓰지 않으면 파일이 늘어나지 않는다 */
	if (len > 0)
		s->size = Max(s->size, s->pos);
}

static void
op_write(Stress *s)
{
	write_len(s, rnd_len(s, s->base + WINDOW - s->pos));
}

static void
read_len(Stress *s, int64 len)
{
	int64		expect = Max(0, Min(len, s->size - s->pos));
	size_t		got;

	snprintf(s->lastop, sizeof(s->lastop), "read " INT64_FORMAT " at " INT64_FORMAT,
			 len, s->pos);
	got = BufFileRead(s->f, s->rbuf, len);
	if ((int64) got != expect)
		FAIL(s, "read returned %zu, expected " INT64_FORMAT, got, expect);
	for (int64 i = 0; i < expect; i++)
		if (s->rbuf[i] != m_byte(s, s->pos + i))
			FAIL(s, "byte at " INT64_FORMAT " is %d, expected %d",
				 s->pos + i, s->rbuf[i], m_byte(s, s->pos + i));
	s->pos += expect;
}

static void
op_read(Stress *s)
{
	read_len(s, rnd_len(s, MAXIO));
}

/* window가 허용하는 만큼, 한 블록보다 긴 연속된 읽기나 쓰기 */
static void
op_wide_run(Stress *s)
{
	bool		writing = !s->readonly && rnd(s, 0, 1) == 0;
	int			n = (int) rnd(s, 2, 8);

	for (int i = 0; i < n; i++)
	{
		int64		len = rnd(s, BLCKSZ + 1, MAXIO);

		if (writing)
			write_len(s, Min(len, s->base + WINDOW - s->pos));
		else
			read_len(s, len);
	}
}

/* 파일의 여분 버퍼 수를 줄이거나, 현재 블록을 점유하거나 점유를 내려놓는다 */
static void
op_buffers(Stress *s)
{
	int			n = (int) rnd(s, 1, 16);
	bool		lower = rnd(s, 0, 1) == 0;
	int64		blk = BufFileTellBlock(s->f);

	snprintf(s->lastop, sizeof(s->lastop), "%s %d",
			 lower ? "limit buffers" : n <= 12 ? "hold block" : "unhold block",
			 lower ? n : (int) blk);
	if (lower)
		BufFileLimitBuffers(s->f, n);
	else if (n <= 12)
		(void) BufFileHoldBlock(s->f, blk);
	else
		BufFileUnholdBlock(s->f, blk);
}

static void
op_peek(Stress *s)
{
	int64		skip = rnd(s, 0, 16);
	int64		size = rnd_len(s, s->pos - s->base - skip);
	size_t		got;
	int			fileno;
	pgoff_t		offset;

	/* 파일 시작에서는 skip이 있어도 peek이 아무것도 돌려주지 않는다 */
	if (s->pos == 0)
	{
		snprintf(s->lastop, sizeof(s->lastop), "peek at the start");
		if (BufFilePeekBackward(s->f, s->rbuf, 1 + skip, skip) != 0)
			FAIL(s, "peek returned data");
		return;
	}
	if (size <= 0 || s->pos - skip > s->size)
		return;
	snprintf(s->lastop, sizeof(s->lastop), "peek " INT64_FORMAT " skip " INT64_FORMAT
			 " at " INT64_FORMAT, size, skip, s->pos);
	got = BufFilePeekBackward(s->f, s->rbuf, size, skip);
	if ((int64) got != size)
		FAIL(s, "peek returned %zu, expected " INT64_FORMAT, got, size);
	BufFileTell(s->f, &fileno, &offset);
	if ((int64) fileno * SEGSIZE + offset != s->pos)
		FAIL(s, "peek moved the position");
	for (int64 i = 0; i < size; i++)
	{
		int64		p = s->pos - skip - size + i;

		if (s->rbuf[i] != m_byte(s, p))
			FAIL(s, "peeked byte at " INT64_FORMAT " is %d, expected %d",
				 p, s->rbuf[i], m_byte(s, p));
	}
}

static void
op_tell(Stress *s)
{
	int			fileno;
	pgoff_t		offset;

	snprintf(s->lastop, sizeof(s->lastop), "tell at " INT64_FORMAT, s->pos);
	BufFileTell(s->f, &fileno, &offset);
	if ((int64) fileno * SEGSIZE + offset != s->pos)
		FAIL(s, "tell gave (%d, " INT64_FORMAT ")", fileno, (int64) offset);
}

/* 파일이 끝나는 세그먼트의 끝 */
static int64
seek_limit(Stress *s)
{
	return s->size > 0 ? ((s->size - 1) / SEGSIZE + 1) * SEGSIZE : SEGSIZE;
}

static void
op_seek(Stress *s)
{
	int64		target = rnd_pos(s);
	int64		save;
	int			r;

	switch (rnd(s, 0, 5))
	{
		case 0:
			snprintf(s->lastop, sizeof(s->lastop), "seek cur to " INT64_FORMAT, target);
			r = BufFileSeek(s->f, 0, (pgoff_t) (target - s->pos), SEEK_CUR);
			break;
		case 1:
			target = s->size;
			snprintf(s->lastop, sizeof(s->lastop), "seek end " INT64_FORMAT, target);
			r = BufFileSeek(s->f, 0, 0, SEEK_END);
			break;
		case 2:
			target = (target / BLCKSZ) * BLCKSZ;
			if (target < s->base)
				return;
			snprintf(s->lastop, sizeof(s->lastop), "seek block to " INT64_FORMAT, target);
			r = BufFileSeekBlock(s->f, target / BLCKSZ);
			break;
		case 4:
			/* 끝 너머라 쓰기가 구멍을 남기며, 때로는 블록 경계에 맞춘다 */
			target = s->size + rnd(s, 1, 3 * BLCKSZ);
			if (rnd(s, 0, 1))
				target = (target + BLCKSZ - 1) / BLCKSZ * BLCKSZ;
			target = Min(target, s->base + WINDOW);
			if (target <= s->size)
				return;
			snprintf(s->lastop, sizeof(s->lastop), "seek past end to " INT64_FORMAT,
					 target);
			do_seek(s, target);
			return;
		case 5:
			/* 마지막 다음 세그먼트로, 읽기가 아무것도 얻지 못하는 곳 */
			save = s->pos;
			target = seek_limit(s) + rnd(s, 1, BLCKSZ);
			snprintf(s->lastop, sizeof(s->lastop), "seek far to " INT64_FORMAT,
					 target);
			do_seek(s, target);
			op_tell(s);
			snprintf(s->lastop, sizeof(s->lastop), "read far at " INT64_FORMAT,
					 target);
			if (BufFileRead(s->f, s->rbuf, 1) != 0)
				FAIL(s, "read past the end returned data");
			do_seek(s, save);
			return;
		default:
			snprintf(s->lastop, sizeof(s->lastop), "seek to " INT64_FORMAT, target);
			do_seek(s, target);
			return;
	}
	if (r != 0)
		FAIL(s, "seek failed");
	s->pos = target;
}

static void
op_verify(Stress *s)
{
	int64		save = s->pos;

	snprintf(s->lastop, sizeof(s->lastop), "verify");
	do_seek(s, s->base);
	while (s->pos < s->size)
		op_read(s);
	do_seek(s, save);
}

/* fileset 파일을 자르거나, 닫았다가 다시 연다 */
static void
op_fileset(Stress *s)
{
	if (!s->readonly && rnd(s, 0, 2) == 0)
	{
		int64		target = rnd_pos(s);

		snprintf(s->lastop, sizeof(s->lastop), "truncate to " INT64_FORMAT, target);
		BufFileTruncateFileSet(s->f, (int) (target / SEGSIZE),
							   (pgoff_t) (target % SEGSIZE));
		/* 잘려 나간 부분은 파일이 다시 커지면 구멍으로 읽힌다 */
		memset(s->data + (target - s->base), 0, s->size - target);
		s->size = target;
		s->pos = Min(s->pos, target);
	}
	else
	{
		bool		rdonly = rnd(s, 0, 3) == 0;
		int64		save = s->pos;

		snprintf(s->lastop, sizeof(s->lastop), "reopen %s",
				 rdonly ? "read-only" : "read-write");
		BufFileClose(s->f);
		s->f = BufFileOpenFileSet(&s->fs, FSNAME, rdonly ? O_RDONLY : O_RDWR,
								  false);
		s->readonly = rdonly;
		do_seek(s, save);
	}
}

/* 임시 파일을 세그먼트 번호와 그 안의 오프셋까지 뒤로 잘라낸다 */
static void
truncate_temp(BufFile *f, int fileno, pgoff_t offset)
{
	BufFileTruncateTemp(f, fileno, offset);
}

/*
 * 실패한 쓰기를 되돌릴 때처럼 임시 파일을 뒤로 잘라낸다.  세그먼트 끝에서의
 * 자르기는 다음 세그먼트의 시작으로도, 꽉 찬 세그먼트의 오프셋으로도
 * 지정할 수 있다.
 */
static void
op_truncate_temp(Stress *s)
{
	int64		target = rnd_pos(s);
	int			fileno = (int) (target / SEGSIZE);
	pgoff_t		offset = (pgoff_t) (target % SEGSIZE);

	if (offset == 0 && fileno > 0 && rnd(s, 0, 1) == 0)
	{
		fileno--;
		offset = (pgoff_t) SEGSIZE;
	}
	snprintf(s->lastop, sizeof(s->lastop), "truncate temporary to (%d, " INT64_FORMAT ")",
			 fileno, (int64) offset);
	truncate_temp(s->f, fileno, offset);
	memset(s->data + (target - s->base), 0, s->size - target);
	s->size = target;
	s->pos = Min(s->pos, target);
}

/* fileset 파일을 내보내며, 이로써 파일은 읽기 전용이 된다 */
static void
op_export(Stress *s)
{
	if (s->kind != 1 || s->readonly)
		return;
	snprintf(s->lastop, sizeof(s->lastop), "export");
	BufFileExportFileSet(s->f);
	s->readonly = true;
}

static void
stress_one(Stress *s, int nops)
{
	for (s->opno = 1; s->opno <= nops; s->opno++)
	{
		int64		c = rnd(s, 0, 999);

		CHECK_FOR_INTERRUPTS();
		if (c < 320)
		{
			if (s->readonly)
				op_read(s);
			else
				op_write(s);
		}
		else if (c < 560)
			op_read(s);
		else if (c < 720)
			op_seek(s);
		else if (c < 780)
			op_tell(s);
		else if (c < 880)
			op_peek(s);
		else if (c < 900)
			op_verify(s);
		else if (c < 960)
		{
			if (s->kind == 1)
				op_fileset(s);
			else if (rnd(s, 0, 2) == 0)
				op_truncate_temp(s);
		}
		else if (c < 963)
			op_export(s);
		else if (c < 983)
			op_wide_run(s);
		else if (!s->fixedbufs)
			op_buffers(s);
	}
	op_verify(s);
}

/*
 * test_spill_buffile_stress(seed, nops, kind, boundary)
 *
 * 임시 파일(kind 0)이나 fileset 파일(kind 1)에 무작위 동작 nops개를
 * 실행한다.  boundary가 없으면 동작은 처음 WINDOW 바이트 안에 머물고,
 * boundary가 있으면 파일이 먼저 거의 꽉 찬 세그먼트를 얻고 동작은 그
 * 세그먼트의 끝 근처에 머문다.  홀수 시드는 파일이 시작할 때의 버퍼 수를
 * 유지한다.  'ok'를 반환하거나, 실패한 스텝을 지목하는 에러를 일으킨다.
 */
PG_FUNCTION_INFO_V1(test_spill_buffile_stress);
Datum
test_spill_buffile_stress(PG_FUNCTION_ARGS)
{
	int64		seed = PG_GETARG_INT64(0);
	int32		nops = PG_GETARG_INT32(1);
	int32		kind = PG_GETARG_INT32(2);
	bool		boundary = PG_GETARG_BOOL(3);
	Stress		s;

	memset(&s, 0, sizeof(s));
	s.kind = kind;
	pg_prng_seed(&s.rng, (uint64) seed);
	s.fixedbufs = (seed % 2) != 0;
	/* 첫 세그먼트가 끝나기 직전에서 시작하므로, 파일은 그 경계를 넘는다 */
	s.base = boundary ? SEGSIZE - 16 * BLCKSZ : 0;
	s.data = palloc0(WINDOW);
	s.wbuf = palloc(MAXIO);
	s.rbuf = palloc(MAXIO);

	if (kind == 1)
	{
		FileSetInit(&s.fs);
		s.f = BufFileCreateFileSet(&s.fs, FSNAME);
	}
	else
		s.f = BufFileCreateTemp(false);

	/* fileset의 파일은 에러 뒤에도 남으므로, 에러에서도 삭제한다 */
	PG_TRY();
	{
		/* window 아래를 순차적으로 채운다 */
		if (s.base > 0)
		{
			uint8	   *chunk = palloc(1024 * 1024);

			for (int64 p = 0; p < s.base; p += 1024 * 1024)
			{
				int64		n = Min(1024 * 1024, s.base - p);

				for (int64 i = 0; i < n; i++)
					chunk[i] = pattern_byte(0, p + i);
				BufFileWrite(s.f, chunk, n);
				CHECK_FOR_INTERRUPTS();
			}
			pfree(chunk);
			s.size = s.pos = s.base;
		}

		stress_one(&s, nops);

		BufFileClose(s.f);
	}
	PG_FINALLY();
	{
		if (kind == 1)
			FileSetDeleteAll(&s.fs);
	}
	PG_END_TRY();
	PG_RETURN_TEXT_P(cstring_to_text("ok"));
}

/*
 * 의미 검사.  각 검사는 자신의 파일을 준비하고 true 또는 false를 보고한다.
 */

/* 서브트랜잭션 안에서 실행해, 한 바이트 쓰기가 에러를 일으키는지 여부 */
static bool
write_errors(BufFile *f)
{
	MemoryContext oldcxt = CurrentMemoryContext;
	ResourceOwner oldowner = CurrentResourceOwner;
	bool		errored = false;
	char		c = 'x';

	BeginInternalSubTransaction(NULL);
	MemoryContextSwitchTo(oldcxt);
	PG_TRY();
	{
		BufFileWrite(f, &c, 1);
		BufFileSeek(f, 0, 0, SEEK_SET);
		ReleaseCurrentSubTransaction();
	}
	PG_CATCH();
	{
		MemoryContextSwitchTo(oldcxt);
		FlushErrorState();
		RollbackAndReleaseCurrentSubTransaction();
		errored = true;
	}
	PG_END_TRY();
	MemoryContextSwitchTo(oldcxt);
	CurrentResourceOwner = oldowner;
	return errored;
}

static bool
all_zero(const char *buf, size_t n)
{
	for (size_t i = 0; i < n; i++)
		if (buf[i] != 0)
			return false;
	return true;
}

/* 같은 세그먼트 안에서 끝을 넘은 쓰기는 0으로 된 구멍을 남긴다 */
static bool
check_hole_in_segment(void)
{
	BufFile    *f = BufFileCreateTemp(false);
	char		buf[100];
	bool		ok;

	BufFileWrite(f, "0123456789", 10);
	BufFileSeek(f, 0, 100, SEEK_SET);
	BufFileWrite(f, "x", 1);
	BufFileSeek(f, 0, 10, SEEK_SET);
	ok = BufFileRead(f, buf, 90) == 90 && all_zero(buf, 90);
	BufFileClose(f);
	return ok;
}

/* 다음 세그먼트에서 시작하는 쓰기는 0으로 읽히는 구멍을 남긴다 */
static bool
check_hole_across_segments(void)
{
	BufFile    *f = BufFileCreateTemp(false);
	char		buf[100];
	bool		ok;

	BufFileWrite(f, "0123456789", 10);
	BufFileSeek(f, 1, 0, SEEK_SET);
	BufFileWrite(f, "x", 1);
	BufFileSeek(f, 0, 10, SEEK_SET);
	ok = BufFileRead(f, buf, 100) == 100 && all_zero(buf, 100);
	BufFileClose(f);
	return ok;
}

/* 꽉 찬 세그먼트의 끝은 다음 세그먼트의 시작으로 보고된다 */
static bool
check_tell_at_segment_end(void)
{
	BufFile    *f = BufFileCreateTemp(false);
	int			fileno;
	pgoff_t		offset;

	BufFileSeek(f, 0, (pgoff_t) (SEGSIZE - 1), SEEK_SET);
	BufFileWrite(f, "x", 1);
	BufFileTell(f, &fileno, &offset);
	BufFileClose(f);
	return fileno == 1 && offset == 0;
}

/* fileset 파일의 크기는 아직 내려쓰지 않은 것도 계산에 넣는다 */
static bool
check_size_counts_buffer(void)
{
	FileSet		fs;
	BufFile    *f;
	bool		ok;

	FileSetInit(&fs);
	f = BufFileCreateFileSet(&fs, "size");
	BufFileWrite(f, "0123456789", 10);
	ok = BufFileSize(f) == 10;
	BufFileClose(f);
	FileSetDeleteAll(&fs);
	return ok;
}

/* 끝으로 seek하는 것은 아직 내려쓰지 않은 것도 계산에 넣는다 */
static bool
check_seek_end_counts_buffer(void)
{
	BufFile    *f = BufFileCreateTemp(false);
	int			fileno;
	pgoff_t		offset;

	BufFileWrite(f, "0123456789", 10);
	BufFileSeek(f, 0, 0, SEEK_SET);
	BufFileSeek(f, 0, 0, SEEK_END);
	BufFileTell(f, &fileno, &offset);
	BufFileClose(f);
	return fileno == 0 && offset == 10;
}

/* 메모리 컨텍스트와 그 자식들에서 사용 중인 바이트 */
static int64
context_used(MemoryContext cxt)
{
	MemoryContextCounters c;

	MemoryContextMemConsumed(cxt, &c);
	return (int64) (c.totalspace - c.freespace);
}

/* temp_file_extra_buffers를 'extra'로 설정해 만든 임시 파일 */
static BufFile *
temp_file_with_extra(int extra)
{
	int			nestlevel = NewGUCNestLevel();
	char		val[12];
	BufFile    *f;

	snprintf(val, sizeof(val), "%d", extra);
	(void) set_config_option("temp_file_extra_buffers", val, PGC_USERSET,
							 PGC_S_SESSION, GUC_ACTION_SAVE, true, 0, false);
	f = BufFileCreateTemp(false);
	AtEOXact_GUC(true, nestlevel);
	return f;
}

/* 'cxt'가 'base' 바이트를 쓰던 때 이후로 그 안에 할당된 버퍼 수 */
static int
pool_buffers(MemoryContext cxt, int64 base)
{
	return (int) ((context_used(cxt) - base) / BLCKSZ);
}

/* 블록 'blk'의 시작에서 100바이트를 읽는다; 읽은 블록 수를 반환한다 */
static int64
read_in_block(BufFile *f, int blk)
{
	char		buf[100];
	int64		before = pgBufferUsage.temp_blks_read;

	BufFileSeekBlock(f, blk);
	BufFileReadExact(f, buf, sizeof(buf));
	return pgBufferUsage.temp_blks_read - before;
}

/*
 * 여러 블록에 걸친 레코드를 차례로 쓰고 나서 읽을 때, 첫 레코드가 차지한
 * 것보다 더 많은 버퍼 메모리가 필요하지 않은지 여부.  파일은 기본 설정을
 * 쓴다.
 */
static void
check_wide_memory(bool *write_kept, bool *read_kept)
{
	MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext,
											  "test_spill wide",
											  ALLOCSET_DEFAULT_SIZES);
	MemoryContext oldcxt = MemoryContextSwitchTo(cxt);
	char	   *rec = palloc0(20000);
	BufFile    *f;
	int64		base;

	f = BufFileCreateTemp(false);
	BufFileWrite(f, rec, 20000);
	base = context_used(cxt);
	for (int i = 0; i < 40; i++)
		BufFileWrite(f, rec, 20000);
	*write_kept = context_used(cxt) - base < BLCKSZ;

	BufFileSeek(f, 0, 0, SEEK_SET);
	BufFileReadExact(f, rec, 20000);
	base = context_used(cxt);
	for (int i = 0; i < 40; i++)
		BufFileReadExact(f, rec, 20000);
	*read_kept = context_used(cxt) - base < BLCKSZ;

	BufFileClose(f);
	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(cxt);
}

/*
 * 음수 위치나 가장 먼 위치를 넘는 곳으로의 seek은 실패하고, 아무것도
 * 옮기지 않는다.
 */
static bool
check_seek_rejects(void)
{
	BufFile    *f = BufFileCreateTemp(false);
	int			fileno;
	pgoff_t		offset;
	bool		ok;

	BufFileWrite(f, "0123456789", 10);
	BufFileSeek(f, 0, 5, SEEK_SET);
	ok = BufFileSeek(f, 0, -6, SEEK_CUR) == EOF &&
		BufFileSeek(f, -1, 0, SEEK_SET) == EOF &&
		BufFileSeek(f, INT_MAX, 1, SEEK_SET) == EOF;
	BufFileTell(f, &fileno, &offset);
	BufFileClose(f);
	return ok && fileno == 0 && offset == 5;
}

/*
 * 끝에서 두 세그먼트 너머의 쓰기는 그 앞의 세그먼트들을 만든다.  파일을
 * 읽기 전용으로 다시 열면 처음 열 바이트와 그 쓰기 사이는 0으로 읽히고,
 * 파일은 온전한 크기를 가진다.
 */
static bool
check_far_write(void)
{
	FileSet		fs;
	BufFile    *f;
	char		buf[100];
	bool		ok;

	FileSetInit(&fs);
	f = BufFileCreateFileSet(&fs, "far");
	BufFileWrite(f, "0123456789", 10);
	ok = BufFileSeek(f, 2, BLCKSZ, SEEK_SET) == 0;
	BufFileWrite(f, "y", 1);
	BufFileClose(f);
	f = BufFileOpenFileSet(&fs, "far", O_RDONLY, false);
	BufFileSeek(f, 0, 10, SEEK_SET);
	ok = ok && BufFileRead(f, buf, 100) == 100 && all_zero(buf, 100);
	BufFileSeek(f, 1, SEGSIZE - 50, SEEK_SET);
	ok = ok && BufFileRead(f, buf, 100) == 100 && all_zero(buf, 100);
	BufFileSeek(f, 2, BLCKSZ - 1, SEEK_SET);
	ok = ok && BufFileRead(f, buf, 100) == 2 && buf[0] == 0 && buf[1] == 'y';
	ok = ok && BufFileSize(f) == 2 * SEGSIZE + BLCKSZ + 1;
	BufFileClose(f);
	FileSetDeleteAll(&fs);
	return ok;
}

/*
 * 덧붙인 뒤에는 덧붙인 부분 앞의 구멍이 0으로 읽히고 대상은 읽기
 * 전용이다.
 */
static void
check_append(bool *hole_zero, bool *read_only)
{
	FileSet		fs;
	BufFile    *t;
	BufFile    *src;
	char		buf[10];

	FileSetInit(&fs);
	t = BufFileCreateFileSet(&fs, "target");
	BufFileWrite(t, "0123456789", 10);
	src = BufFileCreateFileSet(&fs, "source");
	BufFileWrite(src, "abcdefghij", 10);
	BufFileClose(src);
	src = BufFileOpenFileSet(&fs, "source", O_RDONLY, false);
	BufFileAppend(t, src);
	BufFileSeek(t, 0, 10, SEEK_SET);
	*hole_zero = BufFileRead(t, buf, 10) == 10 && all_zero(buf, 10);
	*read_only = write_errors(t);
	BufFileClose(t);
	FileSetDeleteAll(&fs);
}

/*
 * 정렬의 리더가 그렇듯이 읽기 전용으로 연 대상에 덧붙이면 둘 모두의 크기와
 * 데이터를 얻고, 대상의 짧은 세그먼트는 0으로 읽힌다
 */
static bool
check_append_read_only(void)
{
	FileSet		fs;
	BufFile    *t;
	BufFile    *src;
	char		buf[10];
	bool		ok;

	FileSetInit(&fs);
	t = BufFileCreateFileSet(&fs, "target");
	BufFileWrite(t, "0123456789", 10);
	BufFileClose(t);
	src = BufFileCreateFileSet(&fs, "source");
	BufFileWrite(src, "abcdefghij", 10);
	BufFileClose(src);
	t = BufFileOpenFileSet(&fs, "target", O_RDONLY, false);
	src = BufFileOpenFileSet(&fs, "source", O_RDONLY, false);
	ok = BufFileAppend(t, src) == SEGSIZE / BLCKSZ;
	ok = ok && BufFileSize(t) == SEGSIZE + 10;
	BufFileSeek(t, 1, 0, SEEK_SET);
	ok = ok && BufFileRead(t, buf, 10) == 10 && memcmp(buf, "abcdefghij", 10) == 0;
	BufFileSeek(t, 0, 10, SEEK_SET);
	ok = ok && BufFileRead(t, buf, 10) == 10 && all_zero(buf, 10);
	BufFileSeek(t, 0, 0, SEEK_SET);
	ok = ok && BufFileRead(t, buf, 10) == 10 && memcmp(buf, "0123456789", 10) == 0;
	BufFileClose(t);
	FileSetDeleteAll(&fs);
	return ok;
}

/* 한 위치에 쓴 다음 다른 곳을 읽어, 쓴 것이 내려쓰이게 한다 */
static void
write_out(BufFile *f, int fileno, pgoff_t offset, const char *data, size_t n)
{
	char		c;

	BufFileSeek(f, fileno, offset, SEEK_SET);
	BufFileWrite(f, data, n);
	BufFileSeek(f, 0, 0, SEEK_SET);
	BufFileReadExact(f, &c, 1);
}

/*
 * 임시 파일을 두 번째 세그먼트에서 첫 번째 세그먼트 안으로 뒤로 잘라내면
 * 자른 지점 앞의 데이터는 남는다.  두 번째 세그먼트를 다시 써도 그 지점
 * 뒤의 데이터는 되살아나지 않는다.
 */
static bool
check_truncate_temp_across_segments(void)
{
	BufFile    *f = BufFileCreateTemp(false);
	char		buf[10];
	int			fileno;
	pgoff_t		offset;
	bool		ok;

	write_out(f, 0, (pgoff_t) (SEGSIZE - 5), "0123456789", 10);
	BufFileSeek(f, 1, 5, SEEK_SET);
	truncate_temp(f, 0, (pgoff_t) (SEGSIZE - 2));
	BufFileTell(f, &fileno, &offset);
	ok = fileno == 0 && offset == SEGSIZE - 2 && BufFileRead(f, buf, 1) == 0;
	write_out(f, 0, (pgoff_t) (SEGSIZE - 2), "ab", 2);
	write_out(f, 1, 0, "z", 1);
	write_out(f, 1, 3, "y", 1);
	BufFileSeek(f, 0, (pgoff_t) (SEGSIZE - 5), SEEK_SET);
	ok = ok && BufFileRead(f, buf, 10) == 9 && memcmp(buf, "012abz", 6) == 0 &&
		all_zero(buf + 6, 2) && buf[8] == 'y';
	BufFileClose(f);
	return ok;
}

/*
 * 파일을 훑고 지나가며 풀을 채운 뒤에 블록 경계를 넘나들며 앞뒤로 읽어도
 * 어느 블록도 다시 읽지 않는다
 */
static bool
check_round_trip_keeps_blocks(void)
{
	BufFile    *f = temp_file_with_extra(4);
	char		buf[1000];
	int64		boundary = 11 * BLCKSZ;
	int64		before = 0;
	bool		ok = true;

	memset(buf, 'x', sizeof(buf));
	for (int64 n = 0; n < 20 * BLCKSZ; n += sizeof(buf))
		BufFileWrite(f, buf, sizeof(buf));
	BufFileSeek(f, 0, 0, SEEK_SET);
	for (int64 n = sizeof(buf); n < boundary; n += sizeof(buf))
		BufFileReadExact(f, buf, sizeof(buf));

	for (int i = 0; i < 51 && ok; i++)
	{
		/* 두 블록이 모두 들어온 두 번째 왕복부터 센다 */
		if (i == 1)
			before = pgBufferUsage.temp_blks_read;
		BufFileSeek(f, 0, (pgoff_t) (boundary - 4), SEEK_SET);
		ok = BufFileRead(f, buf, 8) == 8 &&
			BufFilePeekBackward(f, buf, 8, 0) == 8;
	}
	BufFileClose(f);
	return ok && pgBufferUsage.temp_blks_read == before;
}

/*
 * 버퍼 수를 줄이면 새 한도를 넘는 버퍼를 내려쓰고 해제하며, 파일은 쓴
 * 그대로 다시 읽힌다
 */
static bool
check_limit_buffers(void)
{
	MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext,
											  "test_spill limit",
											  ALLOCSET_DEFAULT_SIZES);
	MemoryContext oldcxt = MemoryContextSwitchTo(cxt);
	BufFile    *f = temp_file_with_extra(8);
	char		buf[BLCKSZ];
	int64		used;
	bool		ok = true;

	for (int b = 0; b < 8; b++)
	{
		memset(buf, 'a' + b, BLCKSZ);
		BufFileWrite(f, buf, BLCKSZ);
	}
	/* 각 블록의 일부를 그 블록만의 버퍼에 더티로 남긴다 */
	for (int b = 7; b >= 0; b--)
	{
		BufFileSeek(f, 0, (pgoff_t) b * BLCKSZ + 100, SEEK_SET);
		BufFileWrite(f, "0123456789", 10);
	}
	used = context_used(cxt);
	BufFileLimitBuffers(f, 2);
	ok = used - context_used(cxt) >= 6 * BLCKSZ;

	BufFileSeek(f, 0, 0, SEEK_SET);
	for (int b = 0; b < 8 && ok; b++)
		ok = BufFileRead(f, buf, BLCKSZ) == BLCKSZ && buf[0] == 'a' + b &&
			memcmp(buf + 100, "0123456789", 10) == 0 &&
			buf[110] == 'a' + b && buf[BLCKSZ - 1] == 'a' + b;
	BufFileClose(f);
	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(cxt);
	return ok;
}

/*
 * 위치를 하나의 오프셋으로 받는 함수들.  실패한 seek은 아무것도 옮기지
 * 않는다.  fileset 자르기는 두 번째 세그먼트가 필요하므로 'segments'일
 * 때만 돈다.
 */
static bool
check_pos_functions(bool segments)
{
	int64		maxpos = (int64) INT_MAX * SEGSIZE;
	FileSet		fs;
	BufFile    *f;
	char		buf[10];
	bool		ok;

	FileSetInit(&fs);
	f = BufFileCreateFileSet(&fs, "pos");
	BufFileWrite(f, "0123456789", 10);
	ok = BufFileTellPos(f) == 10 &&
		BufFileSeekPos(f, -3, SEEK_END) == 0 && BufFileTellPos(f) == 7 &&
		BufFileRead(f, buf, 10) == 3 && memcmp(buf, "789", 3) == 0;
	/* SEEK_END인 BufFileSeek()는 세그먼트와 오프셋을 무시한다 */
	ok = ok && BufFileSeek(f, 0, -3, SEEK_END) == 0 && BufFileTellPos(f) == 10;
	ok = ok && BufFileSeekPos(f, -11, SEEK_END) == EOF &&
		BufFileSeekPos(f, PG_INT64_MAX, SEEK_END) == EOF &&
		BufFileSeekPos(f, PG_INT64_MAX, SEEK_CUR) == EOF &&
		BufFileSeekPos(f, maxpos + 1, SEEK_SET) == EOF &&
		BufFileTellPos(f) == 10;
	ok = ok && BufFileSeekPos(f, maxpos, SEEK_SET) == 0 &&
		BufFileTellPos(f) == maxpos && BufFileRead(f, buf, 1) == 0;

	/* 마지막 위치를 넘거나, 오버플로하거나, 음수인 블록 번호 */
	ok = ok && BufFileSeekBlock(f, maxpos / BLCKSZ) == 0 &&
		BufFileTellPos(f) == maxpos &&
		BufFileSeekBlock(f, maxpos / BLCKSZ + 1) == EOF &&
		BufFileSeekBlock(f, PG_INT64_MAX / BLCKSZ + 1) == EOF &&
		BufFileSeekBlock(f, -1) == EOF && BufFileTellPos(f) == maxpos;

	if (segments)
	{
		ok = ok && BufFileSeekPos(f, SEGSIZE + 5, SEEK_SET) == 0;
		BufFileWrite(f, "abcde", 5);
		BufFileTruncateFileSetPos(f, SEGSIZE - 2);
		ok = ok && BufFileSize(f) == SEGSIZE - 2 &&
			BufFileTellPos(f) == SEGSIZE - 2;
		BufFileSeekPos(f, SEGSIZE - 4, SEEK_SET);
		ok = ok && BufFileRead(f, buf, 10) == 2 && all_zero(buf, 2);
	}
	BufFileClose(f);
	FileSetDeleteAll(&fs);

	/* 위치로 뒤로 잘라낸 임시 파일 */
	f = BufFileCreateTemp(false);
	BufFileWrite(f, "0123456789", 10);
	BufFileTruncateTempPos(f, 4);
	ok = ok && BufFileSize(f) == 4 && BufFileTellPos(f) == 4 &&
		BufFileSeekPos(f, 0, SEEK_SET) == 0 &&
		BufFileRead(f, buf, 10) == 4 && memcmp(buf, "0123", 4) == 0;
	BufFileClose(f);
	return ok;
}

/* 논리 파일의 오프셋으로 seek한다 */
static void
seek_to(BufFile *f, int64 pos)
{
	BufFileSeek(f, (int) (pos / SEGSIZE), (pgoff_t) (pos % SEGSIZE), SEEK_SET);
}

static int64
tell_pos(BufFile *f)
{
	int			fileno;
	pgoff_t		offset;

	BufFileTell(f, &fileno, &offset);
	return (int64) fileno * SEGSIZE + offset;
}

/*
 * 파일을 'from'부터 끝까지 읽었을 때, 'head'로 시작하고 그 뒤는 0이되 끝의
 * 'tail'만 예외인 'n' 바이트인지 여부
 */
static bool
reads_as(BufFile *f, int64 from, int64 n, const char *head, int nhead,
		 const char *tail, int ntail)
{
	char		buf[BLCKSZ];
	int64		got = 0;
	size_t		r;

	seek_to(f, from);
	while ((r = BufFileRead(f, buf, sizeof(buf))) > 0)
	{
		for (size_t i = 0; i < r; i++, got++)
		{
			char		want = 0;

			if (got >= n)
				return false;
			if (got < nhead)
				want = head[got];
			else if (got >= n - ntail)
				want = tail[got - (n - ntail)];
			if (buf[i] != want)
				return false;
		}
	}
	return got == n;
}

/*
 * 열 바이트가 내려쓰였고, 3 * BLCKSZ의 한 바이트까지 구멍이 있으며, 그
 * 바이트는 아직 버퍼에만 있는 임시 파일
 */
static BufFile *
file_with_hole(void)
{
	BufFile    *f = BufFileCreateTemp(false);

	write_out(f, 0, 0, "0123456789", 10);
	seek_to(f, 3 * BLCKSZ);
	BufFileWrite(f, "x", 1);
	return f;
}

/*
 * 그 구멍 안에서 자르면 파일은 그 길이로 남는다.  파일은 그 뒤 거기서부터
 * 커지고, 더 안쪽에서 다시 자를 수 있다.
 */
static bool
check_truncate_temp_in_hole(void)
{
	BufFile    *f = file_with_hole();
	bool		ok;

	truncate_temp(f, 0, 100);
	ok = tell_pos(f) == 100 && reads_as(f, 0, 100, "0123456789", 10, NULL, 0);
	BufFileWrite(f, "y", 1);
	ok = ok && reads_as(f, 0, 101, "0123456789", 10, "y", 1);
	truncate_temp(f, 0, 50);
	ok = ok && reads_as(f, 0, 50, "0123456789", 10, NULL, 0);
	truncate_temp(f, 0, 5);
	ok = ok && reads_as(f, 0, 5, "01234", 5, NULL, 0);
	BufFileClose(f);
	return ok;
}

/* 같은 것을, 그 쓰기가 시작하는 곳과 바로 그 뒤에서 자른다 */
static bool
check_truncate_temp_at_buffer(void)
{
	BufFile    *f = file_with_hole();
	bool		ok;

	truncate_temp(f, 0, 3 * BLCKSZ);
	ok = tell_pos(f) == 3 * BLCKSZ &&
		reads_as(f, 0, 3 * BLCKSZ, "0123456789", 10, NULL, 0);
	BufFileClose(f);

	f = file_with_hole();
	BufFileWrite(f, "yz", 2);
	truncate_temp(f, 0, 3 * BLCKSZ + 1);
	ok = ok && tell_pos(f) == 3 * BLCKSZ + 1 &&
		reads_as(f, 0, 3 * BLCKSZ + 1, "0123456789", 10, "x", 1);
	BufFileClose(f);
	return ok;
}

/*
 * 디스크상 끝 아래에서의 자르기: 버퍼로 읽어 들인 블록 안, 그리고
 * 덧붙였지만 아직 내려쓰지 않은 데이터 앞
 */
static bool
check_truncate_temp_on_disk(void)
{
	BufFile    *f = BufFileCreateTemp(false);
	char		data[100];
	char		c;
	bool		ok;

	for (int i = 0; i < 100; i++)
		data[i] = 'a' + i % 26;
	write_out(f, 0, 0, data, 100);
	seek_to(f, 50);
	BufFileReadExact(f, &c, 1);
	truncate_temp(f, 0, 70);
	ok = reads_as(f, 0, 70, data, 70, NULL, 0);
	truncate_temp(f, 0, 20);
	ok = ok && reads_as(f, 0, 20, data, 20, NULL, 0);
	BufFileClose(f);

	f = BufFileCreateTemp(false);
	write_out(f, 0, 0, data, 100);
	seek_to(f, 100);
	BufFileWrite(f, data, 50);
	truncate_temp(f, 0, 80);
	ok = ok && reads_as(f, 0, 80, data, 80, NULL, 0);
	BufFileClose(f);
	return ok;
}

/*
 * 꽉 찬 세그먼트의 끝과 그 너머에서의 자르기(그 세그먼트나 다음
 * 세그먼트의 오프셋으로 지정), 그리고 둘에 걸친 버퍼 안으로의 자르기
 */
static bool
check_truncate_temp_segment_end(void)
{
	BufFile    *f;
	bool		ok = true;

	/* 끝에서, 첫 세그먼트의 끝으로 그리고 다음 세그먼트로 지정 */
	for (int form = 0; form < 2; form++)
	{
		f = BufFileCreateTemp(false);
		write_out(f, 0, (pgoff_t) (SEGSIZE - 5), "0123456789", 10);
		BufFileSeek(f, 1, 0, SEEK_SET);
		if (form == 0)
			truncate_temp(f, 0, (pgoff_t) SEGSIZE);
		else
			truncate_temp(f, 1, 0);
		ok = ok && tell_pos(f) == SEGSIZE;
		BufFileWrite(f, "ab", 2);
		ok = ok && reads_as(f, SEGSIZE - 5, 7, "01234ab", 7, NULL, 0);
		BufFileClose(f);
	}

	/* 그 너머에서, 첫 세그먼트 안의 오프셋으로 지정 */
	f = BufFileCreateTemp(false);
	write_out(f, 0, (pgoff_t) (SEGSIZE - 5), "0123456789", 10);
	truncate_temp(f, 0, (pgoff_t) (SEGSIZE + 3));
	ok = ok && reads_as(f, SEGSIZE - 5, 8, "01234567", 8, NULL, 0);
	BufFileClose(f);

	/* 끝에 걸친 아직 내려쓰지 않은 버퍼 안으로, 그다음 그 앞으로 */
	f = BufFileCreateTemp(false);
	seek_to(f, SEGSIZE - 10);
	BufFileWrite(f, "0123456789abcdefghij", 20);
	truncate_temp(f, 1, 5);
	ok = ok && reads_as(f, SEGSIZE - 10, 15, "0123456789abcde", 15, NULL, 0);
	truncate_temp(f, 0, (pgoff_t) (SEGSIZE - 20));
	ok = ok && tell_pos(f) == SEGSIZE - 20 &&
		reads_as(f, SEGSIZE - 25, 5, NULL, 0, NULL, 0);
	BufFileClose(f);
	return ok;
}

/* 서브트랜잭션 안에서 실행해, 역방향 peek이 에러를 일으키는지 여부 */
static bool
peek_errors(BufFile *f, size_t size, size_t skip)
{
	MemoryContext oldcxt = CurrentMemoryContext;
	ResourceOwner oldowner = CurrentResourceOwner;
	bool		errored = false;
	char		buf[16];

	BeginInternalSubTransaction(NULL);
	MemoryContextSwitchTo(oldcxt);
	PG_TRY();
	{
		(void) BufFilePeekBackward(f, buf, size, skip);
		ReleaseCurrentSubTransaction();
	}
	PG_CATCH();
	{
		MemoryContextSwitchTo(oldcxt);
		FlushErrorState();
		RollbackAndReleaseCurrentSubTransaction();
		errored = true;
	}
	PG_END_TRY();
	MemoryContextSwitchTo(oldcxt);
	CurrentResourceOwner = oldowner;
	return errored;
}

/*
 * 파일 시작에서의 역방향 peek은 0을 반환하고, 시작에 닿는 역방향 peek은
 * 바이트를 반환하며, 어느 쪽도 위치를 옮기지 않는다
 */
static bool
check_peek_at_start(void)
{
	BufFile    *f = BufFileCreateTemp(false);
	char		buf[10];
	bool		ok;

	BufFileWrite(f, "0123456789", 10);
	BufFileSeek(f, 0, 0, SEEK_SET);
	ok = BufFilePeekBackward(f, buf, 4, 0) == 0 &&
		BufFilePeekBackward(f, buf, 4, 7) == 0 && tell_pos(f) == 0;
	BufFileSeek(f, 0, 5, SEEK_SET);
	ok = ok && BufFilePeekBackward(f, buf, 3, 2) == 3 &&
		memcmp(buf, "012", 3) == 0 && tell_pos(f) == 5;
	BufFileClose(f);
	return ok;
}

/*
 * 파일 시작보다 앞에서 시작하는 역방향 peek은 에러를 일으키고, 파일은
 * 전과 같이 읽힌다
 */
static bool
check_peek_outside_fails(void)
{
	BufFile    *f = BufFileCreateTemp(false);
	bool		ok;

	BufFileWrite(f, "0123456789", 10);
	BufFileSeek(f, 0, 3, SEEK_SET);
	ok = peek_errors(f, 4, 0) && peek_errors(f, 2, 2);
	ok = ok && reads_as(f, 0, 10, "0123456789", 10, NULL, 0);
	BufFileClose(f);
	return ok;
}

/*
 * 세그먼트의 끝에 걸친 아직 내려쓰지 않은 데이터 안으로 fileset 파일을 뒤로
 * 잘라내면 파일은 그 길이로 남는다
 */
static bool
check_truncate_fileset_unwritten(void)
{
	FileSet		fs;
	BufFile    *f;
	bool		ok;

	FileSetInit(&fs);
	f = BufFileCreateFileSet(&fs, "cut");
	BufFileSeek(f, 0, (pgoff_t) (SEGSIZE - 10), SEEK_SET);
	BufFileWrite(f, "0123456789abcdefghij", 20);
	BufFileTruncateFileSet(f, 1, 5);
	ok = BufFileSize(f) == SEGSIZE + 5 && tell_pos(f) == SEGSIZE + 5 &&
		reads_as(f, SEGSIZE - 10, 15, "0123456789abcde", 15, NULL, 0);
	BufFileClose(f);
	FileSetDeleteAll(&fs);
	return ok;
}

static void
put_check(ReturnSetInfo *rsinfo, const char *name, bool holds)
{
	Datum		values[2];
	bool		nulls[2] = {false, false};

	values[0] = CStringGetTextDatum(name);
	values[1] = BoolGetDatum(holds);
	tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
}

/*
 * 위치 색인이 여러 번 솎아진 넘친 저장소에서의 seek: 세 읽기 포인터가
 * 차례로 멀리 떨어진 행에 닿고, 포인터 2는 포인터 1 바로 다음에 닿으며,
 * 올바른 키를 다시 읽어야 한다.
 */
static bool
check_posindex_seeks(void)
{
	int			eflags = EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND;
	int64		nrows = 300000;
	int64		prev = 0;
	TupleDesc	desc;
	Tuplestorestate *ts;
	TupleTableSlot *slot;
	Datum		values[1];
	bool		nulls[1] = {false};
	bool		isnull;
	bool		ok = true;

	desc = CreateTemplateTupleDesc(1);
	TupleDescInitEntry(desc, 1, "k", INT8OID, -1, 0);
	TupleDescFinalize(desc);
	ts = tuplestore_begin_heap(true, false, 64);
	tuplestore_set_eflags(ts, eflags);
	for (int p = 1; p < 3; p++)
		(void) tuplestore_alloc_read_pointer(ts, eflags);
	slot = MakeSingleTupleTableSlot(desc, &TTSOpsMinimalTuple);
	for (int64 i = 0; i < nrows; i++)
	{
		values[0] = Int64GetDatum(i);
		tuplestore_putvalues(ts, desc, values, nulls);
	}

	for (int64 k = 0; ok && k < 300; k++)
	{
		int			p = k % 3;
		int64		target = p == 2 ? prev + 3 : (k * 7919) % nrows;

		tuplestore_select_read_pointer(ts, p);
		ok = tuplestore_seek(ts, target) &&
			tuplestore_gettupleslot(ts, true, false, slot) &&
			DatumGetInt64(slot_getattr(slot, 1, &isnull)) == target;
		prev = target;
	}

	/* 마지막 행 다음, 그리고 뒤로 가면 마지막 행이 나오는 EOF에서 */
	ok = ok && tuplestore_seek(ts, nrows) &&
		tuplestore_gettupleslot(ts, false, false, slot) &&
		DatumGetInt64(slot_getattr(slot, 1, &isnull)) == nrows - 2;
	ok = ok && tuplestore_seek(ts, nrows + 1) &&
		tuplestore_gettupleslot(ts, false, false, slot) &&
		DatumGetInt64(slot_getattr(slot, 1, &isnull)) == nrows - 1;
	ok = ok && !tuplestore_seek(ts, nrows + 2);

	ExecDropSingleTupleTableSlot(slot);
	tuplestore_end(ts);
	return ok;
}

/*
 * 1GB 세그먼트의 끝 근처에 쓰는 검사는 sparse 파일이 없는 파일 시스템에서
 * 그만큼 디스크가 필요하므로 'segments'가 참일 때만 돈다
 */
PG_FUNCTION_INFO_V1(test_spill_buffile_semantics);
Datum
test_spill_buffile_semantics(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	bool		segments = PG_GETARG_BOOL(0);
	bool		hole_zero,
				read_only,
				write_kept,
				read_kept;

	InitMaterializedSRF(fcinfo, 0);

	put_check(rsinfo, "hole_in_segment_reads_zero", check_hole_in_segment());
	if (segments)
	{
		put_check(rsinfo, "hole_across_segments_reads_zero",
				  check_hole_across_segments());
		put_check(rsinfo, "tell_at_segment_end_is_next_segment",
				  check_tell_at_segment_end());
	}
	put_check(rsinfo, "size_counts_buffered_data", check_size_counts_buffer());
	put_check(rsinfo, "seek_end_counts_buffered_data", check_seek_end_counts_buffer());
	put_check(rsinfo, "seek_rejects_negative_and_too_far", check_seek_rejects());
	if (segments)
		put_check(rsinfo, "far_write_fills_segments_with_zeros",
				  check_far_write());
	put_check(rsinfo, "append_to_read_only_target", check_append_read_only());
	if (segments)
		put_check(rsinfo, "truncate_temporary_across_segments",
				  check_truncate_temp_across_segments());
	put_check(rsinfo, "truncate_temporary_in_hole", check_truncate_temp_in_hole());
	put_check(rsinfo, "truncate_temporary_at_buffer",
			  check_truncate_temp_at_buffer());
	put_check(rsinfo, "truncate_temporary_on_disk", check_truncate_temp_on_disk());
	if (segments)
	{
		put_check(rsinfo, "truncate_temporary_segment_end",
				  check_truncate_temp_segment_end());
		put_check(rsinfo, "truncate_fileset_unwritten_across_segments",
				  check_truncate_fileset_unwritten());
	}
	put_check(rsinfo, "peek_at_start_returns_zero", check_peek_at_start());
	put_check(rsinfo, "peek_outside_file_fails", check_peek_outside_fails());
	put_check(rsinfo, "round_trip_at_boundary_keeps_blocks",
			  check_round_trip_keeps_blocks());
	put_check(rsinfo, "limit_buffers_writes_out_and_frees",
			  check_limit_buffers());
	put_check(rsinfo, "position_functions", check_pos_functions(segments));
	check_append(&hole_zero, &read_only);
	put_check(rsinfo, "append_hole_reads_zero", hole_zero);
	put_check(rsinfo, "append_leaves_target_read_only", read_only);
	check_wide_memory(&write_kept, &read_kept);
	put_check(rsinfo, "wide_sequential_write_keeps_memory", write_kept);
	put_check(rsinfo, "wide_sequential_read_keeps_memory", read_kept);
	put_check(rsinfo, "tuplestore_seeks_with_thinned_index",
			  check_posindex_seeks());
	return (Datum) 0;
}

/*
 * Tuplestore 스트레스.  두 저장소가 같은 호출을 받는다: ts[0]은 모든 것을
 * 메모리에 두고 ts[1]은 몇 블록 뒤에 넘치므로, 한쪽의 모든 결과는 다른
 * 쪽의 결과와 같아야 한다.  행은 키와, 길이와 바이트가 키에서 정해지는
 * 페이로드를 가진다.
 */
#define TS_MEM_KB	(1024 * 1024)
#define TS_SPILL_KB 64
#define TS_NPTRS	4
#define TS_MAXBYTES ((int64) 64 * 1024 * 1024)

typedef struct TsStress
{
	Tuplestorestate *ts[2];
	TupleDesc	desc;
	TupleTableSlot *slot[2];
	int			eflags[TS_NPTRS];	/* 각 읽기 포인터의 플래그 */
	int			nptrs;
	int			active;
	bool		trimming;		/* trim하므로 역방향 이동 없음 */
	int64		nextkey;
	int32	   *width;			/* 키별 페이로드 폭 */
	int64		widthsize;
	int			maxwidth;
	bool		narrow;			/* 몇 바이트짜리 행, 드물게 비워짐 */
	int64		bytes;
	char	   *payload;
	pg_prng_state rng;
	int			opno;
	char		lastop[128];
} TsStress;

static int64
ts_rnd(TsStress *t, int64 lo, int64 hi)
{
	if (hi <= lo)
		return lo;
	return lo + (int64) pg_prng_uint64_range(&t->rng, 0, hi - lo);
}

static inline char
payload_byte(int64 key, int i)
{
	return 'a' + (key * 7 + i) % 26;
}

static bool
ts_backward_ok(TsStress *t)
{
	return !t->trimming && (t->eflags[t->active] & EXEC_FLAG_BACKWARD) != 0;
}

static void
ts_put(TsStress *t)
{
	int64		key = t->nextkey++;
	int64		c = ts_rnd(t, 0, 99);
	int			w;
	Datum		values[2];
	bool		nulls[2] = {false, false};
	text	   *p;

	if (t->narrow)
		w = ts_rnd(t, 1, 8);
	else if (c < 60)
		w = ts_rnd(t, 1, 200);
	else if (c < 85)
		w = ts_rnd(t, 200, 2000);
	else if (c < 95)
		w = ts_rnd(t, 2000, 9000);
	else
		w = ts_rnd(t, 9000, t->maxwidth);
	if (t->bytes + w > TS_MAXBYTES)
		w = 1;
	t->bytes += w;

	if (key >= t->widthsize)
	{
		t->widthsize *= 2;
		t->width = repalloc_array(t->width, int32, t->widthsize);
	}
	t->width[key] = w;
	for (int i = 0; i < w; i++)
		t->payload[i] = payload_byte(key, i);
	p = cstring_to_text_with_len(t->payload, w);

	snprintf(t->lastop, sizeof(t->lastop), "put key " INT64_FORMAT " width %d",
			 key, w);
	values[0] = Int64GetDatum(key);
	values[1] = PointerGetDatum(p);
	for (int i = 0; i < 2; i++)
		tuplestore_putvalues(t->ts[i], t->desc, values, nulls);
	pfree(p);
}

/* 페이로드를 검사한 뒤 반환하는, 슬롯 i에 있는 행의 키 */
static int64
ts_slot_key(TsStress *t, int i)
{
	bool		isnull;
	int64		key = DatumGetInt64(slot_getattr(t->slot[i], 1, &isnull));
	text	   *p = DatumGetTextPP(slot_getattr(t->slot[i], 2, &isnull));
	char	   *d = VARDATA_ANY(p);

	if (key < 0 || key >= t->nextkey || VARSIZE_ANY_EXHDR(p) != t->width[key])
		FAIL(t, "store %d returned key " INT64_FORMAT " with width %zu",
			 i, key, (size_t) VARSIZE_ANY_EXHDR(p));
	for (int j = 0; j < t->width[key]; j++)
		if (d[j] != payload_byte(key, j))
			FAIL(t, "store %d key " INT64_FORMAT " byte %d is wrong", i, key, j);
	return key;
}

static void
ts_get(TsStress *t)
{
	bool		forward = !ts_backward_ok(t) || ts_rnd(t, 0, 2) != 0;
	bool		copy = ts_rnd(t, 0, 1) == 0;
	bool		found[2];

	snprintf(t->lastop, sizeof(t->lastop), "get %s on pointer %d",
			 forward ? "forward" : "backward", t->active);
	for (int i = 0; i < 2; i++)
		found[i] = tuplestore_gettupleslot(t->ts[i], forward, copy, t->slot[i]);
	if (found[0] != found[1])
		FAIL(t, "in memory %s, spilled %s", found[0] ? "found" : "none",
			 found[1] ? "found" : "none");
	if (found[0] && ts_slot_key(t, 0) != ts_slot_key(t, 1))
		FAIL(t, "keys differ");
}

static void
ts_move(TsStress *t)
{
	bool		forward = !ts_backward_ok(t) || ts_rnd(t, 0, 2) != 0;
	bool		r[2];
	int64		n = ts_rnd(t, 0, 3) == 0 ? 1 : ts_rnd(t, 0, 60);
	bool		advance = ts_rnd(t, 0, 1) == 0;

	snprintf(t->lastop, sizeof(t->lastop), "%s " INT64_FORMAT " %s on pointer %d",
			 advance ? "advance" : "skip", advance ? 1 : n,
			 forward ? "forward" : "backward", t->active);
	for (int i = 0; i < 2; i++)
		r[i] = advance ? tuplestore_advance(t->ts[i], forward) :
			tuplestore_skiptuples(t->ts[i], n, forward);
	if (r[0] != r[1])
		FAIL(t, "in memory %d, spilled %d", r[0], r[1]);
}

static void
ts_seek(TsStress *t)
{
	int64		tell = tuplestore_tell(t->ts[0]);
	int64		count = tuplestore_tuple_count(t->ts[0]);
	int64		target;
	bool		r[2];

	if (ts_backward_ok(t))
		target = ts_rnd(t, 0, count + 1);
	else if (tell <= count)
		target = ts_rnd(t, tell + 1, count + 1);
	else
		return;

	snprintf(t->lastop, sizeof(t->lastop), "seek to " INT64_FORMAT " from "
			 INT64_FORMAT " of " INT64_FORMAT " on pointer %d",
			 target, tell, count, t->active);
	for (int i = 0; i < 2; i++)
		r[i] = tuplestore_seek(t->ts[i], target);
	if (r[0] != r[1])
		FAIL(t, "in memory %d, spilled %d", r[0], r[1]);
}

static void
ts_pointer(TsStress *t)
{
	int64		c = ts_rnd(t, 0, 9);

	if (c < 5)
	{
		t->active = ts_rnd(t, 0, t->nptrs - 1);
		snprintf(t->lastop, sizeof(t->lastop), "select pointer %d", t->active);
		for (int i = 0; i < 2; i++)
			tuplestore_select_read_pointer(t->ts[i], t->active);
	}
	else if (c < 8)
	{
		int			src = ts_rnd(t, 0, t->nptrs - 1);
		int			dst = ts_rnd(t, 0, t->nptrs - 1);

		snprintf(t->lastop, sizeof(t->lastop), "copy pointer %d to %d", src, dst);
		for (int i = 0; i < 2; i++)
			tuplestore_copy_read_pointer(t->ts[i], src, dst);
		t->eflags[dst] = t->eflags[src];
	}
	else if (c < 9)
	{
		if (!(t->eflags[t->active] & EXEC_FLAG_REWIND))
			return;
		snprintf(t->lastop, sizeof(t->lastop), "rescan pointer %d", t->active);
		for (int i = 0; i < 2; i++)
			tuplestore_rescan(t->ts[i]);
	}
	else
	{
		/* 좁은 행에서는 초기에만 한다. 그렇지 않으면 저장소가 결코 넘치지 않는다 */
		if (!t->trimming || (t->narrow && t->nextkey >= 500))
			return;
		snprintf(t->lastop, sizeof(t->lastop), "trim");
		for (int i = 0; i < 2; i++)
			tuplestore_trim(t->ts[i]);
	}
}

static void
ts_compare_state(TsStress *t)
{
	if (tuplestore_tell(t->ts[0]) != tuplestore_tell(t->ts[1]))
		FAIL(t, "tell " INT64_FORMAT " in memory, " INT64_FORMAT " spilled",
			 tuplestore_tell(t->ts[0]), tuplestore_tell(t->ts[1]));
	if (tuplestore_ateof(t->ts[0]) != tuplestore_ateof(t->ts[1]))
		FAIL(t, "at EOF differs");
	if (tuplestore_tuple_count(t->ts[0]) != tuplestore_tuple_count(t->ts[1]))
		FAIL(t, "tuple count differs");
}

/*
 * test_spill_tuplestore_stress(seed, nops, maxwidth)
 *
 * 두 저장소 모두에 무작위 호출을 nops번 실행하며, 행은 최대 maxwidth
 * 바이트이다.  maxwidth가 0이면 행은 1에서 8바이트이고 저장소는 드물게
 * 비워지므로, 넘친 저장소는 그 위치 색인을 솎아낼 만큼 많은 행을 얻는다.
 * tuplestore_trim()은 메모리에 있는 저장소에만 작용하므로, trim하는 시드는
 * 역방향으로 이동하지 않는다.  나머지 시드는 읽기 포인터에 무작위
 * BACKWARD 및 REWIND 플래그를 주고 trim하지 않는다.
 */
PG_FUNCTION_INFO_V1(test_spill_tuplestore_stress);
Datum
test_spill_tuplestore_stress(PG_FUNCTION_ARGS)
{
	int64		seed = PG_GETARG_INT64(0);
	int32		nops = PG_GETARG_INT32(1);
	int32		maxwidth = PG_GETARG_INT32(2);
	TsStress	t;
	bool		spilled = false;

	memset(&t, 0, sizeof(t));
	pg_prng_seed(&t.rng, (uint64) seed);
	t.narrow = maxwidth == 0;
	t.maxwidth = Max(maxwidth, 9000);
	t.payload = palloc(t.maxwidth);
	t.widthsize = 1024;
	t.width = palloc_array(int32, t.widthsize);
	t.trimming = ts_rnd(&t, 0, 2) == 0;
	t.nptrs = ts_rnd(&t, 1, TS_NPTRS);
	for (int p = 0; p < t.nptrs; p++)
		t.eflags[p] = t.trimming ? 0 :
			(ts_rnd(&t, 0, 1) ? EXEC_FLAG_BACKWARD : 0) |
			(ts_rnd(&t, 0, 1) ? EXEC_FLAG_REWIND : 0);

	t.desc = CreateTemplateTupleDesc(2);
	TupleDescInitEntry(t.desc, 1, "k", INT8OID, -1, 0);
	TupleDescInitEntry(t.desc, 2, "p", TEXTOID, -1, 0);
	TupleDescFinalize(t.desc);

	for (int i = 0; i < 2; i++)
	{
		t.ts[i] = tuplestore_begin_heap(false, false,
										i == 0 ? TS_MEM_KB : TS_SPILL_KB);
		tuplestore_set_eflags(t.ts[i], t.eflags[0]);
		for (int p = 1; p < t.nptrs; p++)
			(void) tuplestore_alloc_read_pointer(t.ts[i], t.eflags[p]);
		t.slot[i] = MakeSingleTupleTableSlot(t.desc, &TTSOpsMinimalTuple);
	}

	for (t.opno = 1; t.opno <= nops; t.opno++)
	{
		int64		c = ts_rnd(&t, 0, 999);

		CHECK_FOR_INTERRUPTS();
		if (c < 280)
			ts_put(&t);
		else if (c < 580)
			ts_get(&t);
		else if (c < 740)
			ts_move(&t);
		else if (c < 820)
			ts_seek(&t);
		else if (c < 998)
			ts_pointer(&t);
		else if (!t.narrow || ts_rnd(&t, 0, 399) == 0)
		{
			snprintf(t.lastop, sizeof(t.lastop), "clear");
			for (int i = 0; i < 2; i++)
				tuplestore_clear(t.ts[i]);
		}
		ts_compare_state(&t);
		if (!tuplestore_in_memory(t.ts[1]))
			spilled = true;
	}

	for (int i = 0; i < 2; i++)
	{
		ExecDropSingleTupleTableSlot(t.slot[i]);
		tuplestore_end(t.ts[i]);
	}
	if (!spilled)
		ereport(ERROR,
				(errmsg_internal("the store meant to spill stayed in memory")));
	PG_RETURN_TEXT_P(cstring_to_text("ok"));
}

/*
 * 활성 읽기 포인터의 다음 행을 가져와 그 키를 검사한다.
 */
static void
ts_expect_row(Tuplestorestate *ts, TupleTableSlot *slot, bool forward,
			  int64 expect)
{
	bool		isnull;

	if (!tuplestore_gettupleslot(ts, forward, false, slot))
		ereport(ERROR,
				(errmsg_internal("no row where " INT64_FORMAT " should be",
								 expect)));
	if (DatumGetInt64(slot_getattr(slot, 1, &isnull)) != expect)
		ereport(ERROR,
				(errmsg_internal("row " INT64_FORMAT " where " INT64_FORMAT
								 " should be",
								 DatumGetInt64(slot_getattr(slot, 1, &isnull)),
								 expect)));
}

/*
 * temp_file_limit을 'limit'로 설정하고 키 'from'부터 put이 실패할 때까지
 * 행을 put하며, 읽기가 성공하는 동안 읽기 포인터 1은 끝에 둔다.  put이
 * 실패한 키를 반환하고, *back에는 그 뒤 포인터 1이 뒤로 가며 읽는 행을
 * 담는다: 여전히 끝에 있으면 마지막 행, 그렇지 않으면 마지막으로 읽은 행의
 * 앞 행이다.
 */
static int64
ts_put_until_failure(Tuplestorestate *ts, TupleDesc desc, Datum *values,
					 bool *nulls, TupleTableSlot *slot, int64 from,
					 const char *limit, int64 *back)
{
	MemoryContext oldcxt = CurrentMemoryContext;
	ResourceOwner oldowner = CurrentResourceOwner;
	volatile int64 row = from;	/* 오류의 longjmp를 거쳐도 유지된다 */
	volatile bool putting = false;
	bool		reading = true;

	for (;;)
	{
		int64		start = row;
		bool		failed = false;

		BeginInternalSubTransaction(NULL);
		MemoryContextSwitchTo(oldcxt);
		PG_TRY();
		{
			(void) set_config_option("temp_file_limit", limit, PGC_SUSET,
									 PGC_S_SESSION, GUC_ACTION_LOCAL, true, 0,
									 false);
			for (; row < from + 100000; row++)
			{
				values[0] = Int64GetDatum(row);
				putting = true;
				tuplestore_putvalues(ts, desc, values, nulls);
				putting = false;
				if (!reading)
					continue;

				/* 다른 읽기 포인터는 끝, 즉 마지막 행 너머에 둔다 */
				tuplestore_select_read_pointer(ts, 1);
				while (tuplestore_gettupleslot(ts, true, false, slot))
					;
				tuplestore_select_read_pointer(ts, 0);
			}
			ReleaseCurrentSubTransaction();
		}
		PG_CATCH();
		{
			ErrorData  *edata;

			MemoryContextSwitchTo(oldcxt);
			edata = CopyErrorData();
			FlushErrorState();
			RollbackAndReleaseCurrentSubTransaction();
			/* 이것이 기다리는 실패만 예상된다 */
			if (edata->sqlerrcode != ERRCODE_CONFIGURATION_LIMIT_EXCEEDED)
				ReThrowError(edata);
			FreeErrorData(edata);
			failed = true;
		}
		PG_END_TRY();
		MemoryContextSwitchTo(oldcxt);
		CurrentResourceOwner = oldowner;
		if (!failed)
			ereport(ERROR,
					(errmsg_internal("no put failed on temp_file_limit")));
		if (putting)
		{
			*back = reading || row == start ? row - 1 : start - 2;
			return row;
		}

		/* put은 들어갔고 읽기가 실패했다: 읽기를 마치고 이후로는 put만 한다 */
		tuplestore_select_read_pointer(ts, 1);
		while (tuplestore_gettupleslot(ts, true, false, slot))
			;
		tuplestore_select_read_pointer(ts, 0);
		row++;
		reading = false;
	}
}

/*
 * temp_file_limit을 넘는 put은 저장소를 이전 그대로 사용 가능하게 남기며,
 * 바로 뒤에 비워질 때도 마찬가지다.  put은 덤프 전에 거부되거나,
 * 'spilled'이면 파일 안으로 도중에 실패한다.  'trimmed'이면 저장소는 뒤로
 * 갈 수 없고, 덤프가 거부될 때 메모리에 trim된 행을 가지고 있다.  검사가
 * 실패하면 에러를 일으키고, 그렇지 않으면 true를 반환한다.
 */
PG_FUNCTION_INFO_V1(test_spill_tuplestore_failed_put);
Datum
test_spill_tuplestore_failed_put(PG_FUNCTION_ARGS)
{
	bool		spilled = PG_GETARG_BOOL(0);
	bool		trimmed = PG_GETARG_BOOL(1);
	int			eflags = trimmed ? 0 : EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND;
	int64		back;
	TupleDesc	desc;
	Tuplestorestate *ts;
	TupleTableSlot *slot;
	Datum		values[2];
	bool		nulls[2] = {false, false};
	char		payload[100];
	int64		row = 0;

	memset(payload, 'x', sizeof(payload));
	desc = CreateTemplateTupleDesc(2);
	TupleDescInitEntry(desc, 1, "k", INT8OID, -1, 0);
	TupleDescInitEntry(desc, 2, "p", TEXTOID, -1, 0);
	TupleDescFinalize(desc);
	values[1] = PointerGetDatum(cstring_to_text_with_len(payload,
														 sizeof(payload)));

	ts = tuplestore_begin_heap(!trimmed, false, 64);
	tuplestore_set_eflags(ts, eflags);
	(void) tuplestore_alloc_read_pointer(ts, eflags);
	slot = MakeSingleTupleTableSlot(desc, &TTSOpsMinimalTuple);

	/* 요청되면 먼저 저장소를 파일에 넣는다. 아직 한도는 두지 않는다 */
	if (spilled)
	{
		for (; tuplestore_in_memory(ts); row++)
		{
			values[0] = Int64GetDatum(row);
			tuplestore_putvalues(ts, desc, values, nulls);
		}
	}

	/* 또는 첫 행을 trim한다. 배열을 아래로 밀기에는 너무 적은 수이다 */
	if (trimmed)
	{
		for (; row < 100; row++)
		{
			values[0] = Int64GetDatum(row);
			tuplestore_putvalues(ts, desc, values, nulls);
		}
		for (int p = 1; p >= 0; p--)
		{
			tuplestore_select_read_pointer(ts, p);
			ts_expect_row(ts, slot, true, 0);
		}
		tuplestore_trim(ts);
	}

	/* 16kB는 덤프를 거부하고, 1MB는 넘친 파일이 먼저 커지게 둔다 */
	row = ts_put_until_failure(ts, desc, values, nulls, slot, row,
							   spilled ? "1024" : "16", &back);

	/* 끝에 있던 포인터는 여전히 같은 행을 뒤에 두고 있다 */
	if (!trimmed)
	{
		tuplestore_select_read_pointer(ts, 1);
		ts_expect_row(ts, slot, false, back);
		tuplestore_select_read_pointer(ts, 0);
	}

	/*
	 * 실패한 put은 아무것도 남기지 않았으므로, 그 키부터 memtuples 배열을
	 * 훨씬 넘어서까지 계속한다
	 */
	for (int i = 0; i < 50000; i++, row++)
	{
		values[0] = Int64GetDatum(row);
		tuplestore_putvalues(ts, desc, values, nulls);
	}
	if (!trimmed)
		tuplestore_rescan(ts);
	for (int64 k = trimmed ? 1 : 0; k < row; k++)
		ts_expect_row(ts, slot, true, k);
	if (tuplestore_gettupleslot(ts, true, false, slot))
		ereport(ERROR,
				(errmsg_internal("a row past the " INT64_FORMAT " put", row)));

	if (!trimmed)
	{
		tuplestore_rescan(ts);
		(void) tuplestore_skiptuples(ts, 30000, true);
		ts_expect_row(ts, slot, true, 30000);
		/* 뒤로 가기는 방금 가져온 행의 앞 행부터 시작한다 */
		(void) tuplestore_skiptuples(ts, 20000, false);
		ts_expect_row(ts, slot, false, 9999);
		tuplestore_select_read_pointer(ts, 1);
		tuplestore_rescan(ts);
		(void) tuplestore_skiptuples(ts, 45000, true);
		ts_expect_row(ts, slot, true, 45000);
	}

	/* 실패한 put 직후 저장소를 비워도 역시 사용 가능하게 남는다 */
	(void) ts_put_until_failure(ts, desc, values, nulls, slot, row,
								spilled ? "1024" : "16", &back);
	tuplestore_clear(ts);
	for (row = 0; row < 10; row++)
	{
		values[0] = Int64GetDatum(row);
		tuplestore_putvalues(ts, desc, values, nulls);
	}
	tuplestore_select_read_pointer(ts, 0);
	if (!trimmed)
		tuplestore_rescan(ts);
	for (int64 k = 0; k < row; k++)
		ts_expect_row(ts, slot, true, k);
	if (tuplestore_gettupleslot(ts, true, false, slot))
		ereport(ERROR,
				(errmsg_internal("a row past the " INT64_FORMAT " put", row)));

	ExecDropSingleTupleTableSlot(slot);
	tuplestore_end(ts);
	PG_RETURN_BOOL(true);
}

/*
 * work_mem 64kB와 기본으로 받는 풀(tuplestore.c 참고)을 쓰는 넘친
 * tuplestore에 대한 버퍼 검사.  행 k는 키 k를 가지며, 읽은 모든 행은 그
 * 포인터가 기대하는 키와 대조해 검사한다.
 */
typedef struct TsBuf
{
	Tuplestorestate *ts;
	TupleDesc	desc;
	TupleTableSlot *slot;
	Datum		values[2];
	bool		nulls[2];
	int64		nextkey;
	int64	   *pos;			/* 각 포인터의 정방향 가져오기가 주는 행 */
	bool	   *eof;			/* 포인터가 끝을 넘어 나아갔다 */
	int			nptrs;
	int			active;			/* 활성 읽기 포인터 */
	bool		bad;
} TsBuf;

static void
tsb_begin(TsBuf *b, int eflags, int nptrs, int width)
{
	char	   *payload = palloc(width);

	memset(payload, 'x', width);
	b->desc = CreateTemplateTupleDesc(2);
	TupleDescInitEntry(b->desc, 1, "k", INT8OID, -1, 0);
	TupleDescInitEntry(b->desc, 2, "p", TEXTOID, -1, 0);
	TupleDescFinalize(b->desc);
	b->values[1] = PointerGetDatum(cstring_to_text_with_len(payload, width));
	pfree(payload);
	b->nulls[0] = b->nulls[1] = false;
	b->nextkey = 0;
	b->nptrs = nptrs;
	b->active = 0;
	b->pos = palloc0_array(int64, nptrs);
	b->eof = palloc0_array(bool, nptrs);
	b->bad = false;
	b->ts = tuplestore_begin_heap((eflags & EXEC_FLAG_BACKWARD) != 0, false, 64);
	tuplestore_set_eflags(b->ts, eflags);
	for (int i = 1; i < nptrs; i++)
		(void) tuplestore_alloc_read_pointer(b->ts, eflags);
	b->slot = MakeSingleTupleTableSlot(b->desc, &TTSOpsMinimalTuple);
}

static void
tsb_put(TsBuf *b, int64 n)
{
	for (int64 i = 0; i < n; i++)
	{
		/* 끝을 넘은 포인터는, 활성이 아니면, 이제 새 행을 다음으로 가진다 */
		for (int p = 0; p < b->nptrs; p++)
		{
			if (p != b->active && b->eof[p])
			{
				b->eof[p] = false;
				b->pos[p] = b->nextkey;
			}
		}
		b->values[0] = Int64GetDatum(b->nextkey++);
		tuplestore_putvalues(b->ts, b->desc, b->values, b->nulls);
	}
}

/* 포인터 p를 최대 n행 이동한다. 가져온 행 수를 반환한다 */
static int64
tsb_read(TsBuf *b, int p, bool forward, int64 n)
{
	int64		got = 0;
	bool		isnull;

	tuplestore_select_read_pointer(b->ts, p);
	b->active = p;

	/*
	 * 커서처럼: 역방향 가져오기는 마지막으로 가져온 행의 앞 행을 주고,
	 * 정방향 가져오기가 끝을 넘어 나아간 뒤에는 마지막 행을 준다
	 */
	while (got < n)
	{
		int64		key;
		int64		want;

		if (b->eof[p] && !forward)
		{
			b->eof[p] = false;
			b->pos[p] = b->nextkey + 1;
		}
		want = forward ? b->pos[p] : b->pos[p] - 2;
		if (!tuplestore_gettupleslot(b->ts, forward, false, b->slot))
		{
			if (forward)
				b->eof[p] = true;
			b->pos[p] = forward ? b->nextkey + 1 : 0;
			break;
		}
		key = DatumGetInt64(slot_getattr(b->slot, 1, &isnull));
		if (isnull || key != want)
			b->bad = true;
		b->pos[p] = forward ? b->pos[p] + 1 : b->pos[p] - 1;
		got++;
	}
	return got;
}

/* tsb_read() 한 번이 읽은 블록 수 */
static int64
tsb_read_cost(TsBuf *b, int p, bool forward, int64 n)
{
	int64		before = pgBufferUsage.temp_blks_read;

	(void) tsb_read(b, p, forward, n);
	return pgBufferUsage.temp_blks_read - before;
}

static void
tsb_seek(TsBuf *b, int p, int64 row)
{
	tuplestore_select_read_pointer(b->ts, p);
	b->active = p;
	if (!tuplestore_seek(b->ts, row))
		b->bad = true;
	b->pos[p] = row;
	b->eof[p] = false;
}

static void
tsb_copy(TsBuf *b, int from, int to)
{
	tuplestore_copy_read_pointer(b->ts, from, to);
	b->pos[to] = b->pos[from];
	b->eof[to] = b->eof[from];
}

/* 파일이 담을 블록 수, 각각 한 번씩 쓴 경우 */
static int64
tsb_blocks(TsBuf *b)
{
	bool		used_disk;
	int64		size;

	tuplestore_get_stats(b->ts, &used_disk, &size);
	return (size + BLCKSZ - 1) / BLCKSZ;
}

/* 저장소를 끝낸다. 읽은 행이 하나라도 기대한 것이 아니면 false */
static bool
tsb_end(TsBuf *b)
{
	bool		ok = !b->bad;

	ExecDropSingleTupleTableSlot(b->slot);
	tuplestore_end(b->ts);
	pfree(b->pos);
	pfree(b->eof);
	return ok;
}

/*
 * 포인터 1은 행 'rest'에 머물고, 'pass'이면 포인터 0이 4000행을 모두
 * 읽는다.  그 뒤 포인터 1이 한 행을 더 읽는 데 드는 블록 수를 반환하며,
 * 잘못된 행이면 -1을 반환한다.
 */
static int64
idle_pointer_reads(int64 rest, bool pass)
{
	TsBuf		b;
	int64		n;

	tsb_begin(&b, EXEC_FLAG_REWIND, 2, 100);
	tsb_put(&b, 4000);
	(void) tsb_read(&b, 1, true, rest);
	if (pass)
		(void) tsb_read(&b, 0, true, 4000);
	n = tsb_read_cost(&b, 1, true, 1);
	return tsb_end(&b) ? n : -1;
}

/* 다른 포인터가 훑고 지나가는 동안 머물러 있는 포인터는 자기 블록을 유지한다 */
static bool
check_idle_pointer_keeps_block(void)
{
	bool		ok = true;

	/* 한 가지 정렬에 의존하지 않도록, 반 블록 떨어진 두 곳 */
	for (int i = 0; i < 2; i++)
	{
		int64		rest = i == 0 ? 2000 : 2035;

		ok = ok && idle_pointer_reads(rest, false) == 0 &&
			idle_pointer_reads(rest, true) == 0;
	}
	return ok;
}

/*
 * 머물러 있는 포인터 네 개는 자기 블록을 유지하며, 그중 하나는 아직 쓰이고
 * 있는 마지막 블록에 있다.  그 동안 포인터 0은 파일을 훑고 지나갔다가
 * 되돌아온다.
 */
static bool
check_idle_pointers_keep_blocks(void)
{
	TsBuf		b;
	int64		reads = 0;

	tsb_begin(&b, EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND, 5, 100);
	tsb_put(&b, 4000);
	(void) tsb_read(&b, 1, true, 500);
	(void) tsb_read(&b, 2, true, 1500);
	(void) tsb_read(&b, 3, true, 2500);
	(void) tsb_read(&b, 4, true, 4000);
	(void) tsb_read(&b, 0, true, 4000);
	(void) tsb_read(&b, 0, false, 4000);
	for (int p = 1; p <= 3; p++)
		reads += tsb_read_cost(&b, p, true, 1);
	reads += tsb_read_cost(&b, 4, false, 1);
	return tsb_end(&b) && reads == 0;
}

/*
 * 복사로 마크하고 열 블록 앞으로 이동한 뒤 복원한 포인터는, 머지 조인의
 * 내부 쪽에서처럼, 읽지 않고 마크된 행을 찾는다
 */
static bool
check_mark_restore_keeps_block(void)
{
	TsBuf		b;
	int64		reads;

	tsb_begin(&b, EXEC_FLAG_REWIND, 2, 100);
	tsb_put(&b, 4000);
	(void) tsb_read(&b, 0, true, 2000);
	tsb_copy(&b, 0, 1);
	(void) tsb_read(&b, 0, true, 700);
	tsb_copy(&b, 1, 0);
	reads = tsb_read_cost(&b, 0, true, 1);
	return tsb_end(&b) && reads == 0;
}

/*
 * 끝보다 300행 뒤에 있는 읽는 쪽은 각 블록을 한 번 읽으며, 그 동안 다른
 * 포인터는 각 행을 추가되는 대로 읽는다
 */
static bool
check_lagging_reader_reads_once(void)
{
	TsBuf		b;
	int64		r0 = pgBufferUsage.temp_blks_read;
	int64		read;

	tsb_begin(&b, EXEC_FLAG_REWIND, 2, 100);
	for (int64 i = 0; i < 6000; i++)
	{
		tsb_put(&b, 1);
		(void) tsb_read(&b, 0, true, 1);
		if (i >= 300)
			(void) tsb_read(&b, 1, true, 1);
	}
	read = pgBufferUsage.temp_blks_read - r0;
	return read <= tsb_blocks(&b) + 1 && tsb_end(&b);
}

/*
 * 끝에 마크된 머지 조인의 내부 쪽은 마크 뒤에 추가된 여러 블록 길이의 행
 * 그룹을 다시 읽는다.  어떤 블록도 두 번 쓰이지 않으며, 마지막 블록은 아직
 * 버퍼에 있다.
 */
static bool
check_mark_at_end_restore(void)
{
	TsBuf		b;
	int64		w0 = pgBufferUsage.temp_blks_written;
	int64		blocks;
	int64		written;

	tsb_begin(&b, EXEC_FLAG_REWIND, 2, 100);
	tsb_put(&b, 3000);
	(void) tsb_read(&b, 0, true, 3000);
	for (int g = 0; g < 5; g++)
	{
		tsb_copy(&b, 0, 1);
		tsb_put(&b, 300);
		(void) tsb_read(&b, 0, true, 300);
		tsb_copy(&b, 1, 0);
		(void) tsb_read(&b, 0, true, 300);
	}
	tsb_put(&b, 300);
	written = pgBufferUsage.temp_blks_written - w0;
	blocks = tsb_blocks(&b);
	return written < blocks && tsb_end(&b);
}

/*
 * 스크롤 커서는 행이 하나 추가될 때마다 끝에서 방향을 바꾼다.  3kB 행은
 * 몇 행마다 블록 경계를 넘는다.  어떤 블록도 두 번 쓰이지 않으며, 마지막
 * 블록은 아직 버퍼에 있다.
 */
static bool
check_turn_at_end_written_once(void)
{
	TsBuf		b;
	int64		w0 = pgBufferUsage.temp_blks_written;
	int64		written;

	tsb_begin(&b, EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND, 1, 3000);
	while (tuplestore_in_memory(b.ts))
		tsb_put(&b, 1);
	(void) tsb_read(&b, 0, true, b.nextkey + 1);
	for (int i = 0; i < 300; i++)
	{
		tsb_put(&b, 1);
		(void) tsb_read(&b, 0, false, 1);
		(void) tsb_read(&b, 0, true, 2);
	}
	written = pgBufferUsage.temp_blks_written - w0;
	return written < tsb_blocks(&b) && tsb_end(&b);
}

/*
 * 끝에 마크된 머지 조인의 내부 쪽은 마크 뒤에 추가된 몇 행을 파일을 읽지
 * 않고 다시 읽는다
 */
static bool
check_mark_at_frontier(void)
{
	TsBuf		b;
	int64		reads = 0;

	tsb_begin(&b, EXEC_FLAG_REWIND, 2, 100);
	while (tuplestore_in_memory(b.ts))
		tsb_put(&b, 1);
	(void) tsb_read(&b, 0, true, b.nextkey + 1);
	for (int g = 0; g < 300; g++)
	{
		tsb_copy(&b, 0, 1);
		tsb_put(&b, 3);
		tsb_copy(&b, 1, 0);
		reads += tsb_read_cost(&b, 0, true, 4);
	}
	return tsb_end(&b) && reads == 0;
}

/*
 * 다른 포인터가 파일을 재스캔하는 동안 머물러 있는 포인터는 자기 블록을
 * 유지한다
 */
static bool
check_rescan_keeps_block(void)
{
	TsBuf		b;
	int64		reads;

	tsb_begin(&b, EXEC_FLAG_REWIND, 2, 100);
	tsb_put(&b, 4000);
	(void) tsb_read(&b, 1, true, 2000);
	(void) tsb_read(&b, 0, true, 3000);
	tuplestore_select_read_pointer(b.ts, 0);
	b.active = 0;
	tuplestore_rescan(b.ts);
	b.pos[0] = 0;
	b.eof[0] = false;
	(void) tsb_read(&b, 0, true, 4000);
	reads = tsb_read_cost(&b, 1, true, 1);
	return tsb_end(&b) && reads == 0;
}

/*
 * 머물러 있는 포인터들은 다른 포인터가 파일 곳곳으로, 그들의 블록 안으로도
 * seek하는 동안 자기 블록을 유지한다
 */
static bool
check_seek_keeps_idle_blocks(void)
{
	TsBuf		b;
	int64		reads = 0;
	uint32		r = 1;

	tsb_begin(&b, EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND, 3, 100);
	tsb_put(&b, 4000);
	(void) tsb_read(&b, 1, true, 1000);
	(void) tsb_read(&b, 2, true, 3000);
	for (int i = 0; i < 200; i++)
	{
		int64		row;

		r = r * 1103515245 + 12345;
		row = i % 10 == 0 ? 1000 + (i / 10) % 3 :
			i % 10 == 5 ? 3000 - (i / 10) % 3 : (r >> 8) % 3999;
		tsb_seek(&b, 0, row);
		(void) tsb_read(&b, 0, true, 1);
	}
	reads += tsb_read_cost(&b, 1, true, 1);
	reads += tsb_read_cost(&b, 2, true, 1);
	return tsb_end(&b) && reads == 0;
}

/*
 * WindowAgg처럼, 포인터 p가 끝에서 lag[p]행 뒤에서 읽는 동안 행이
 * 추가된다
 */
static bool
interleaved_writes_ok(int nptrs, const int *lag, int width, int64 rows)
{
	TsBuf		b;
	int64		w0 = pgBufferUsage.temp_blks_written;
	int64		r0 = pgBufferUsage.temp_blks_read;
	int64		written;
	int64		read;
	int64		idle;
	int64		blocks;

	/* 포인터 nptrs는 아무것도 읽지 않고 파일 중간쯤에 머문다 */
	tsb_begin(&b, EXEC_FLAG_REWIND, nptrs + 1, width);
	while (tuplestore_in_memory(b.ts))
		tsb_put(&b, 1);
	(void) tsb_read(&b, nptrs, true, b.nextkey / 2);
	for (int p = 0; p < nptrs; p++)
		tsb_seek(&b, p, Max(b.nextkey - lag[p], 0));
	for (int64 i = 0; i < rows; i++)
	{
		tsb_put(&b, 1);
		for (int p = 0; p < nptrs; p++)
			(void) tsb_read(&b, p, true, 1);
	}
	written = pgBufferUsage.temp_blks_written - w0;
	read = pgBufferUsage.temp_blks_read - r0;
	idle = tsb_read_cost(&b, nptrs, true, 1);
	blocks = tsb_blocks(&b);

	/*
	 * 어떤 블록도 두 번 쓰이지 않으며, 마지막 블록은 아직 버퍼에 있다.  각
	 * 읽는 쪽은 각 블록을 최대 한 번 읽는다.  머물러 있는 포인터는 자기
	 * 블록을 유지하며, 그 다음 행이 블록보다 넓어 파일에서 읽히는 경우만
	 * 예외다.
	 */
	return written < blocks && read <= nptrs * blocks &&
		(width >= BLCKSZ || idle == 0) && tsb_end(&b);
}

static bool
check_write_end_written_once(void)
{
	static const int far[] = {300, 900};
	static const int near[] = {0, 300};
	static const int close[] = {10, 0};
	static const int same[] = {300, 300};

	return interleaved_writes_ok(2, far, 100, 6000) &&
		interleaved_writes_ok(2, near, 100, 6000) &&
		interleaved_writes_ok(2, close, 100, 6000) &&
		interleaved_writes_ok(2, same, 100, 6000) &&
		interleaved_writes_ok(2, near, 20000, 300);
}

/*
 * 포인터 1이 'skip1'행 뒤로 이동한 뒤, 4000행의 끝에서 'steps'번 뒤로
 * 이동하며 읽은 블록 수.  포인터 0과 1이 번갈아 이동하며, nptrs가 1이면
 * 포인터 1 혼자 이동한다.  포인터 0은 이전 읽기에서 버퍼에 남은 블록이
 * 없도록 먼저 처음까지 거꾸로 읽고 다시 정방향으로 읽는다.  *blocks는
 * 블록 단위의 파일 크기이다.  잘못된 행이면 -1.
 */
static int64
backward_reads(int nptrs, int64 skip1, int64 steps, int64 *blocks)
{
	TsBuf		b;
	int64		before;

	tsb_begin(&b, EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND, 2, 100);
	tsb_put(&b, 4000);
	for (int p = 0; p < 2; p++)
		(void) tsb_read(&b, p, true, 4000);
	(void) tsb_read(&b, 0, false, 4000);
	(void) tsb_read(&b, 0, true, 4000);
	(void) tsb_read(&b, 1, false, skip1);
	before = pgBufferUsage.temp_blks_read;
	for (int64 i = 0; i < steps; i++)
	{
		(void) tsb_read(&b, nptrs > 1 ? 0 : 1, false, 1);
		if (nptrs > 1)
			(void) tsb_read(&b, 1, false, 1);
	}
	before = pgBufferUsage.temp_blks_read - before;
	*blocks = tsb_blocks(&b);
	return tsb_end(&b) ? before : -1;
}

/*
 * 혼자 뒤로 이동하는 포인터는 지나가는 각 블록을 한 번 읽는다.  번갈아
 * 뒤로 이동하는 두 포인터는 각자 혼자일 때를 합친 것보다 거의 더 읽지
 * 않는다.  두 블록에 걸친 행은 뒤쪽 블록에 점유를 남기므로, 다른 포인터가
 * 앞쪽 블록의 버퍼를 가져갈 수 있고, 그러면 그 블록을 다시 읽는다.
 */
static bool
check_backward_pointers_in_turn(void)
{
	int64		blocks;
	int64		alone = backward_reads(1, 1500, 1500, &blocks);
	int64		alone0 = backward_reads(1, 0, 1500, &blocks);
	int64		span = (1500 * blocks + 3999) / 4000 + 1;

	return alone >= 0 && alone0 >= 0 && alone <= span && alone0 <= span &&
		backward_reads(2, 1500, 1500, &blocks) <= alone + alone0 + 3 &&
		backward_reads(2, 30, 1500, &blocks) <= 2 * span + 2 &&
		backward_reads(2, 0, 1500, &blocks) <= alone0 + 2;
}

/*
 * 두 블록보다 넓은 행을 두 포인터가 번갈아 정방향으로 읽으면, 각자
 * 혼자일 때보다 더 많은 블록을 읽지 않는다
 */
static bool
check_wide_rows_in_turn(void)
{
	int64		alone[2] = {0, 0};
	int64		both;

	for (int p = 0; p < 3; p++)
	{
		TsBuf		b;
		int64		before;
		int64		n;

		tsb_begin(&b, EXEC_FLAG_REWIND, 2, 20000);
		tsb_put(&b, 300);
		(void) tsb_read(&b, 1, true, 100);
		before = pgBufferUsage.temp_blks_read;
		for (int i = 0; i < 100; i++)
		{
			if (p != 1)
				(void) tsb_read(&b, 0, true, 1);
			if (p != 0)
				(void) tsb_read(&b, 1, true, 1);
		}
		n = pgBufferUsage.temp_blks_read - before;
		if (!tsb_end(&b))
			return false;
		if (p < 2)
			alone[p] = n;
		else
			both = n;
	}
	return both <= alone[0] + alone[1] + 2;
}

/*
 * 블록 경계를 포함한 구간에서 행마다 앞뒤로 방향을 바꾸어도 아무것도 읽지
 * 않는다: 떠난 블록이 아직 자기 버퍼에 있다
 */
static bool
check_lone_reader_turns_read_nothing(void)
{
	TsBuf		b;
	int64		reads = 0;

	tsb_begin(&b, EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND, 1, 100);
	tsb_put(&b, 4000);
	(void) tsb_read(&b, 0, true, 4000);
	(void) tsb_read(&b, 0, false, 3000);

	/* 행 1000부터 1199까지는 여러 블록 경계에 걸친다 */
	for (int64 r = 0; r < 200; r++)
	{
		(void) tsb_read(&b, 0, true, 1);
		for (int i = 0; i < 25; i++)
		{
			reads += tsb_read_cost(&b, 0, false, 1);
			reads += tsb_read_cost(&b, 0, true, 1);
		}
	}
	return tsb_end(&b) && reads == 0;
}

/*
 * 300개의 포인터가 행이 추가되는 동안 번갈아 읽는다.  그 다음 블록마다
 * 포인터 하나가 머물 때, 블록 순서와 다르게 포인터들을 방문하면 세 블록만
 * 읽는다.  이 세 블록은 어느 포인터도 머물지 않는 블록에 놓인 다음 행들을
 * 위한 것이다.
 */
static bool
check_many_pointers_keep_blocks(void)
{
	TsBuf		b;
	int64		reads;

	tsb_begin(&b, EXEC_FLAG_REWIND, 300, 100);
	for (int64 i = 0; i < 3000; i++)
	{
		tsb_put(&b, 1);
		(void) tsb_read(&b, i % 300, true, 1 + i % 7);
	}
	for (int p = 0; p < 300; p++)
		(void) tsb_read(&b, p, true, 3000);
	if (!tsb_end(&b))
		return false;

	/* 100바이트 행, 블록당 약 70개: 포인터 p는 블록 p에 머문다 */
	tsb_begin(&b, EXEC_FLAG_REWIND, 300, 100);
	tsb_put(&b, 300 * 70);
	for (int p = 0; p < 300; p++)
		(void) tsb_read(&b, p, true, (int64) p * 70 + 1);
	reads = 0;
	for (int p = 0; p < 300; p++)
		reads += tsb_read_cost(&b, p * 97 % 300, true, 1);
	return tsb_end(&b) && reads == 3;
}

/*
 * 점유가 없으면 파일의 풀은 temp_file_extra_buffers개의 버퍼에, 또는
 * BufFileLimitBuffers()가 정한 한도에 머문다.  점유된 블록은 각각
 * 재사용되지 않는 버퍼 하나를 더한다.  두 번 점유된 블록은
 * BufFileUnholdBlock()을 한 번 해도 점유된 채로 남는다.
 */
static bool
check_pool_follows_holds(void)
{
	MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext,
											  "test_spill pool",
											  ALLOCSET_DEFAULT_SIZES);
	MemoryContext oldcxt = MemoryContextSwitchTo(cxt);
	bool		ok = true;

	for (int c = 0; c < 3 && ok; c++)
	{
		int			extra = c == 0 ? 1 : 3;
		int			spare = c == 2 ? 1 : extra;
		BufFile    *f = temp_file_with_extra(extra);
		char		blk[BLCKSZ];
		int64		base;
		int64		reads = 0;

		/* 온전한 블록은 버퍼를 차지하지 않는다 */
		memset(blk, 'a', BLCKSZ);
		for (int i = 0; i < 40; i++)
			BufFileWrite(f, blk, BLCKSZ);
		base = context_used(cxt);
		if (c == 2)
			BufFileLimitBuffers(f, 1);

		for (int i = 0; i < 40; i++)
			(void) read_in_block(f, i);
		ok = pool_buffers(cxt, base) == spare;

		/* 다섯 블록을 점유하되 블록 0은 두 번, 나머지는 훑고 지나간다 */
		for (int i = 0; i < 20; i += 4)
		{
			(void) read_in_block(f, i);
			ok = ok && BufFileHoldBlock(f, i);
		}
		ok = ok && BufFileHoldBlock(f, 0);
		for (int i = 20; i < 40; i++)
			(void) read_in_block(f, i);
		for (int i = 0; i < 20; i += 4)
			reads += read_in_block(f, i);
		ok = ok && reads == 0 && pool_buffers(cxt, base) == 5 + spare;

		/* 각각 점유를 하나씩 내려놓는다: 블록 0만 아직 점유되어 있다 */
		for (int i = 0; i < 20; i += 4)
			BufFileUnholdBlock(f, i);
		for (int i = 20; i < 40; i++)
			(void) read_in_block(f, i);
		ok = ok && read_in_block(f, 0) == 0 && read_in_block(f, 4) == 1 &&
			pool_buffers(cxt, base) == 5 + spare;
		BufFileClose(f);
	}
	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(cxt);
	return ok;
}

/*
 * 점유된 버퍼 다섯 개와 여분 버퍼 세 개에 대한 BufFileLimitBuffers()는
 * 여분이 하나 남을 때까지 풀의 끝에서부터 점유되지 않은 버퍼를 해제하며,
 * 점유된 버퍼에서 멈춘다.  점유된 블록은 자기 버퍼를 유지한다.
 */
static bool
check_limit_keeps_held(void)
{
	MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext,
											  "test_spill limit held",
											  ALLOCSET_DEFAULT_SIZES);
	MemoryContext oldcxt = MemoryContextSwitchTo(cxt);
	bool		ok = true;

	for (int c = 0; c < 2 && ok; c++)
	{
		BufFile    *f = temp_file_with_extra(3);
		char		blk[BLCKSZ];
		int64		base;
		int64		reads = 0;

		memset(blk, 'a', BLCKSZ);
		for (int i = 0; i < 40; i++)
			BufFileWrite(f, blk, BLCKSZ);
		base = context_used(cxt);

		/*
		 * c = 1이면 점유 전에 풀이 버퍼 세 개를 가지므로, 점유되지 않은 두
		 * 버퍼가 점유된 버퍼 앞에 놓여 한도가 미치지 못한다.
		 */
		for (int i = 20; i < 40 && c == 1; i++)
			(void) read_in_block(f, i);
		for (int i = 0; i < 20; i += 4)
		{
			(void) read_in_block(f, i);
			ok = ok && BufFileHoldBlock(f, i);
		}
		for (int i = 20; i < 40; i++)
			(void) read_in_block(f, i);
		ok = ok && pool_buffers(cxt, base) == 8;

		BufFileLimitBuffers(f, 1);
		ok = ok && pool_buffers(cxt, base) == 6 + c;
		for (int i = 20; i < 40; i++)
			(void) read_in_block(f, i);
		for (int i = 0; i < 20; i += 4)
			reads += read_in_block(f, i);
		ok = ok && reads == 0 && pool_buffers(cxt, base) == 6 + c;
		BufFileClose(f);
	}
	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(cxt);
	return ok;
}

/*
 * 자르기는 없애는 블록의 점유를, 두 번 점유된 것까지 모두 없앤다.  그 뒤
 * 그만큼의 다른 블록을 점유해도 버퍼가 늘지 않고, 하나 더 점유하면 하나
 * 는다.
 */
static bool
check_truncate_drops_holds(void)
{
	MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext,
											  "test_spill cut held",
											  ALLOCSET_DEFAULT_SIZES);
	MemoryContext oldcxt = MemoryContextSwitchTo(cxt);
	BufFile    *f = temp_file_with_extra(1);
	char		blk[BLCKSZ];
	int64		base;
	int64		reads = 0;
	bool		ok = true;

	memset(blk, 'a', BLCKSZ);
	for (int i = 0; i < 40; i++)
		BufFileWrite(f, blk, BLCKSZ);
	base = context_used(cxt);

	/* 블록 0, 4, 8, 12, 16을 점유하고 마지막은 두 번 점유한다: 버퍼 여섯 개 */
	for (int i = 0; i < 20; i += 4)
	{
		(void) read_in_block(f, i);
		ok = ok && BufFileHoldBlock(f, i);
	}
	ok = ok && BufFileHoldBlock(f, 16);
	for (int i = 20; i < 40; i++)
		(void) read_in_block(f, i);
	ok = ok && pool_buffers(cxt, base) == 6;

	/* 잘라내면 블록 12와 16이 없어진다; 다른 두 블록이 그 자리를 채운다 */
	truncate_temp(f, 0, 10 * BLCKSZ);
	for (int i = 1; i < 3; i++)
	{
		(void) read_in_block(f, i);
		ok = ok && BufFileHoldBlock(f, i);
	}
	for (int i = 5; i < 8; i++)
		(void) read_in_block(f, i);
	ok = ok && pool_buffers(cxt, base) == 6;

	/* 여섯 번째 점유 블록은 버퍼를 더하고, 여섯 모두 아직 자기 버퍼에 있다 */
	(void) read_in_block(f, 3);
	ok = ok && BufFileHoldBlock(f, 3);
	(void) read_in_block(f, 5);
	for (int i = 0; i < 5; i++)
		reads += read_in_block(f, i);
	reads += read_in_block(f, 8);
	ok = ok && reads == 0 && pool_buffers(cxt, base) == 7;
	BufFileClose(f);
	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(cxt);
	return ok;
}

/*
 * 혼자 읽는 포인터는 자신이 있는 블록만 점유한다: 마지막으로 떠난 블록은 아직
 * 자기 버퍼에 있고, 처음 시작한 블록은 그렇지 않다
 */
static bool
check_lone_reader_leaves_blocks(void)
{
	TsBuf		b;
	int64		back;
	int64		first;

	tsb_begin(&b, EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND, 1, 100);
	tsb_put(&b, 4000);
	(void) tsb_read(&b, 0, true, 2000);
	back = tsb_read_cost(&b, 0, false, 60);
	tuplestore_rescan(b.ts);
	b.pos[0] = 0;
	b.eof[0] = false;
	first = tsb_read_cost(&b, 0, true, 1);
	return tsb_end(&b) && back == 0 && first == 1;
}

/*
 * 포인터 'nptrs'개를 가진 저장소가 빈 저장소보다 더 쓰는 메모리.  포인터
 * 1 이상은 400행씩 떨어져 머문다.  포인터 0은 파일 전체를 읽고, 'back'이면
 * 거꾸로도 읽고 여기저기 seek한다.  *grown은 포인터 0이 처음 200행 뒤에
 * 더한 양이다.  잘못된 행이면 -1.
 */
static int64
store_memory(int nptrs, bool back, int64 *grown)
{
	MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext,
											  "test_spill store",
											  ALLOCSET_DEFAULT_SIZES);
	MemoryContext oldcxt = MemoryContextSwitchTo(cxt);
	int			eflags = EXEC_FLAG_REWIND | (back ? EXEC_FLAG_BACKWARD : 0);
	TsBuf		b;
	int64		before;
	int64		empty;
	int64		used;

	tsb_begin(&b, eflags, nptrs, 100);
	empty = context_used(cxt);
	(void) tsb_end(&b);
	MemoryContextReset(cxt);

	tsb_begin(&b, eflags, nptrs, 100);
	tsb_put(&b, 2000);
	for (int p = 1; p < nptrs; p++)
		(void) tsb_read(&b, p, true, 400 * p);
	(void) tsb_read(&b, 0, true, 200);
	before = context_used(cxt);
	(void) tsb_read(&b, 0, true, 1800);
	if (back)
	{
		(void) tsb_read(&b, 0, false, 1900);
		for (int i = 0; i < 40; i++)
		{
			tsb_seek(&b, 0, (int64) (i * 13 % 40) * 50);
			(void) tsb_read(&b, 0, true, 1);
		}
	}
	used = context_used(cxt);
	*grown = used - before;
	if (!tsb_end(&b))
		used = -1;
	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(cxt);
	return used < 0 ? -1 : used - empty;
}

/*
 * 저장소의 풀은 쓰기 쪽을 위한 버퍼 하나, 자기만의 블록에 머무는 포인터마다
 * 버퍼 하나, 그리고 하나 더를 가지며, 포인터가 파일을 훑고 지나가도, 그 뒤에
 * 거꾸로 읽고 seek을 해도 커지지 않는다
 */
static bool
check_store_pool_follows_pointers(void)
{
	for (int back = 0; back < 2; back++)
	{
		int64		grown1;
		int64		grown5;
		int64		one = store_memory(1, back != 0, &grown1);
		int64		five = store_memory(5, back != 0, &grown5);

		if (one < 0 || five < 0 || grown1 >= BLCKSZ || grown5 >= BLCKSZ)
			return false;

		/* 32비트 빌드는 그 밖에 자체 색인을 따로 가진다, tuplestore.c 참고 */
#if SIZEOF_VOID_P >= 8
		if (one / BLCKSZ != 3 || five / BLCKSZ != 7)
			return false;
#else
		if ((five - one) / BLCKSZ != 4)
			return false;
#endif
	}
	return true;
}

/*
 * 'a'로 된 'nblocks'개 블록과 'tail' 바이트를 더한 파일.  'held'의
 * 블록들은 일부만 읽혀 버퍼가 그것들을 담으며, BufFileHoldBlock()으로
 * 점유된 것은 없다.  'dirtyblk'가 -1이 아니면 그 블록의 오프셋 10에 'c'
 * 100바이트를 쓰고, 그 바이트는 버퍼에 남는다.
 */
static BufFile *
file_with_buffers(int nblocks, int tail, const int *held, int nheld,
				  int dirtyblk)
{
	BufFile    *f = temp_file_with_extra(8);
	char		blk[BLCKSZ];

	memset(blk, 'a', BLCKSZ);
	for (int i = 0; i < nblocks; i++)
		BufFileWrite(f, blk, BLCKSZ);
	if (tail > 0)
		BufFileWrite(f, blk, tail);
	for (int i = 0; i < nheld; i++)
	{
		BufFileSeekBlock(f, held[i]);
		BufFileReadExact(f, blk, 100);
	}
	if (dirtyblk >= 0)
	{
		memset(blk, 'c', 100);
		seek_to(f, (int64) dirtyblk * BLCKSZ + 10);
		BufFileWrite(f, blk, 100);
	}
	return f;
}

/* 파일의 바이트 [from, from + n)이 모두 'c'인지 여부 */
static bool
file_bytes_are(BufFile *f, int64 from, int64 n, char c)
{
	char		buf[BLCKSZ];

	seek_to(f, from);
	while (n > 0)
	{
		int			k = (int) Min(n, (int64) BLCKSZ);

		if (BufFileRead(f, buf, k) != k)
			return false;
		for (int i = 0; i < k; i++)
		{
			if (buf[i] != c)
				return false;
		}
		from += k;
		n -= k;
	}
	return true;
}

/*
 * file_with_buffers()로 만든 파일 위에 블록 'at'부터 'b'로 된 블록 'n'개를
 * 쓴다.  그 파일의 'dirtyblk'가 있다면 연속 블록 안에 있어야 한다.  쓰기는
 * 연속 블록의 각 블록을 한 번 쓰고, 이후 버퍼를 내려써도 더 쓰는 것이
 * 없으며, 파일은 연속 블록에서 'b', 그 주변에서 'a'로 읽힌다.
 */
static bool
write_over_buffers_ok(int nblocks, int tail, const int *held, int nheld,
					  int dirtyblk, int at, int n)
{
	BufFile    *f = file_with_buffers(nblocks, tail, held, nheld, dirtyblk);
	char	   *data = palloc(n * BLCKSZ);
	int64		size = Max(BufFileSize(f), (int64) (at + n) * BLCKSZ);
	int64		runend = (int64) (at + n) * BLCKSZ;
	int64		w0,
				w1,
				w2;
	bool		ok;

	memset(data, 'b', n * BLCKSZ);
	BufFileSeekBlock(f, at);
	w0 = pgBufferUsage.temp_blks_written;
	BufFileWrite(f, data, n * BLCKSZ);
	w1 = pgBufferUsage.temp_blks_written;

	/* 버퍼 하나를 남겨 다른 곳에 사용해서, 나머지는 모두 밀려나게 한다 */
	BufFileLimitBuffers(f, 1);
	seek_to(f, 0);
	BufFileReadExact(f, data, 100);
	w2 = pgBufferUsage.temp_blks_written;

	ok = w1 - w0 == n && w2 == w1 && BufFileSize(f) == size &&
		file_bytes_are(f, (int64) at * BLCKSZ, (int64) n * BLCKSZ, 'b') &&
		(at == 0 || file_bytes_are(f, 0, (int64) at * BLCKSZ, 'a')) &&
		(size == runend || file_bytes_are(f, runend, size - runend, 'a'));
	BufFileClose(f);
	pfree(data);
	return ok;
}

/*
 * 버퍼에 있는 블록 위로 온전한 블록을 연속으로 쓴다: 버퍼에 있는 블록이
 * 가운데에 있는 경우, 일부가 더티인 블록, 양 끝, 나란히 놓인 두 블록,
 * 그리고 연속 블록이 늘리는 더티인 부분 마지막 블록
 */
static bool
check_write_over_buffered_block(void)
{
	static const int mid[] = {5};
	static const int ends[] = {3, 6};
	static const int pair[] = {4, 5};
	static const int last[] = {10};

	return write_over_buffers_ok(10, 0, mid, 1, -1, 3, 4) &&
		write_over_buffers_ok(10, 0, NULL, 0, 5, 3, 4) &&
		write_over_buffers_ok(10, 0, ends, 2, -1, 3, 4) &&
		write_over_buffers_ok(10, 0, pair, 2, -1, 3, 4) &&
		write_over_buffers_ok(10, 100, last, 1, -1, 9, 4);
}

/*
 * 블록 안에서 시작해 버퍼에 있는 블록 위로 이어지는 연속 블록은 쓴 대로
 * 다시 읽힌다
 */
static bool
check_unaligned_write_over_buffer(void)
{
	static const int mid[] = {5};
	BufFile    *f = file_with_buffers(10, 0, mid, 1, -1);
	char	   *data = palloc(3 * BLCKSZ);
	bool		ok;

	memset(data, 'b', 3 * BLCKSZ);
	seek_to(f, 3 * BLCKSZ + 100);
	BufFileWrite(f, data, 3 * BLCKSZ);
	BufFileLimitBuffers(f, 1);
	seek_to(f, 0);
	BufFileReadExact(f, data, 100);
	ok = file_bytes_are(f, 3 * BLCKSZ + 100, 3 * BLCKSZ, 'b') &&
		file_bytes_are(f, 0, 3 * BLCKSZ + 100, 'a') &&
		file_bytes_are(f, 6 * BLCKSZ + 100, 4 * BLCKSZ - 100, 'a');
	BufFileClose(f);
	pfree(data);
	return ok;
}

/*
 * fd.c는 아무것도 쓰기 전에 한도를 검사하므로, 버퍼에 있는 블록 위의 연속
 * 블록을 temp_file_limit이 거부하면 버퍼는 파일과 일치한 상태로 남는다
 */
static bool
check_failed_write_over_buffer(void)
{
	static const int held[] = {3};
	MemoryContext oldcxt = CurrentMemoryContext;
	ResourceOwner oldowner = CurrentResourceOwner;
	BufFile    *f = file_with_buffers(4, 0, held, 1, -1);
	char	   *data = palloc(6 * BLCKSZ);
	char		inbuf[BLCKSZ];
	int64		size;
	volatile bool failed = false;
	bool		ok;

	memset(data, 'b', 6 * BLCKSZ);
	BeginInternalSubTransaction(NULL);
	MemoryContextSwitchTo(oldcxt);
	PG_TRY();
	{
		/* 32kB 파일은 64kB로 커져서는 안 된다 */
		(void) set_config_option("temp_file_limit", "40", PGC_SUSET,
								 PGC_S_SESSION, GUC_ACTION_LOCAL, true, 0,
								 false);
		BufFileSeekBlock(f, 2);
		BufFileWrite(f, data, 6 * BLCKSZ);
		ReleaseCurrentSubTransaction();
	}
	PG_CATCH();
	{
		FlushErrorState();
		RollbackAndReleaseCurrentSubTransaction();
		failed = true;
	}
	PG_END_TRY();
	MemoryContextSwitchTo(oldcxt);
	CurrentResourceOwner = oldowner;

	/* 블록 3을 버퍼에서, 이어서 내려쓴 뒤 파일에서 읽는다 */
	size = BufFileSize(f);
	BufFileSeekBlock(f, 3);
	BufFileReadExact(f, inbuf, BLCKSZ);
	BufFileLimitBuffers(f, 1);
	seek_to(f, 0);
	BufFileReadExact(f, data, 100);
	BufFileSeekBlock(f, 3);
	BufFileReadExact(f, data, BLCKSZ);
	ok = failed && memcmp(inbuf, data, BLCKSZ) == 0 && BufFileSize(f) == size;
	BufFileClose(f);
	pfree(data);
	return ok;
}

PG_FUNCTION_INFO_V1(test_spill_tuplestore_buffers);
Datum
test_spill_tuplestore_buffers(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	int			save_nestlevel = NewGUCNestLevel();

	/* 검사들은 설정과 상관없이 기본 버퍼 풀 기준으로 읽기 횟수를 센다 */
	(void) set_config_option("temp_file_extra_buffers", "1", PGC_USERSET,
							 PGC_S_SESSION, GUC_ACTION_SAVE, true, 0, false);
	InitMaterializedSRF(fcinfo, 0);
	put_check(rsinfo, "idle_pointer_keeps_block",
			  check_idle_pointer_keeps_block());
	put_check(rsinfo, "idle_pointers_keep_blocks",
			  check_idle_pointers_keep_blocks());
	put_check(rsinfo, "mark_restore_keeps_block",
			  check_mark_restore_keeps_block());
	put_check(rsinfo, "rescan_keeps_block", check_rescan_keeps_block());
	put_check(rsinfo, "lagging_reader_reads_once",
			  check_lagging_reader_reads_once());
	put_check(rsinfo, "mark_at_end_restore", check_mark_at_end_restore());
	put_check(rsinfo, "mark_at_frontier", check_mark_at_frontier());
	put_check(rsinfo, "turn_at_end_written_once",
			  check_turn_at_end_written_once());
	put_check(rsinfo, "seek_keeps_idle_blocks",
			  check_seek_keeps_idle_blocks());
	put_check(rsinfo, "write_end_written_once",
			  check_write_end_written_once());
	put_check(rsinfo, "backward_pointers_in_turn",
			  check_backward_pointers_in_turn());
	put_check(rsinfo, "wide_rows_in_turn", check_wide_rows_in_turn());
	put_check(rsinfo, "lone_reader_turns_read_nothing",
			  check_lone_reader_turns_read_nothing());
	put_check(rsinfo, "many_pointers_keep_blocks",
			  check_many_pointers_keep_blocks());
	put_check(rsinfo, "pool_follows_holds", check_pool_follows_holds());
	put_check(rsinfo, "limit_keeps_held", check_limit_keeps_held());
	put_check(rsinfo, "truncate_drops_holds", check_truncate_drops_holds());
	put_check(rsinfo, "lone_reader_leaves_blocks",
			  check_lone_reader_leaves_blocks());
	put_check(rsinfo, "store_pool_follows_pointers",
			  check_store_pool_follows_pointers());
	put_check(rsinfo, "write_over_buffered_block",
			  check_write_over_buffered_block());
	put_check(rsinfo, "unaligned_write_over_buffer",
			  check_unaligned_write_over_buffer());
	put_check(rsinfo, "failed_write_over_buffer",
			  check_failed_write_over_buffer());
	AtEOXact_GUC(true, save_nestlevel);
	return (Datum) 0;
}
