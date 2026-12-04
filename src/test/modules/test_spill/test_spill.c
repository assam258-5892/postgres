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

/* 파일이 끝나는 세그먼트의 끝, seek이 갈 수 있는 한계 */
static int64
seek_limit(Stress *s)
{
	return s->size > 0 ? ((s->size - 1) / SEGSIZE + 1) * SEGSIZE : SEGSIZE;
}

static void
op_seek(Stress *s)
{
	int64		target = rnd_pos(s);
	int			r;

	switch (rnd(s, 0, 5))
	{
		case 0:
			snprintf(s->lastop, sizeof(s->lastop), "seek cur to " INT64_FORMAT, target);
			r = BufFileSeek(s->f, 0, (pgoff_t) (target - s->pos), SEEK_CUR);
			break;
		case 2:
			target = (target / BLCKSZ) * BLCKSZ;
			if (target < s->base)
				return;
			snprintf(s->lastop, sizeof(s->lastop), "seek block to " INT64_FORMAT, target);
			r = BufFileSeekBlock(s->f, target / BLCKSZ);
			break;
		case 4:
			/* 끝을 넘은 곳, 쓰기가 구멍을 남기는 곳 */
			target = s->size + rnd(s, 1, 3 * BLCKSZ);
			/* 짧은 세그먼트 끝에서의 쓰기는 그 세그먼트를 짧게 남긴다 */
			target = Min(target, Min(s->base + WINDOW, seek_limit(s) - 1));
			if (target <= s->size)
				return;
			snprintf(s->lastop, sizeof(s->lastop), "seek past end to " INT64_FORMAT,
					 target);
			do_seek(s, target);
			return;
		case 5:
			/* 마지막 세그먼트의 끝 너머, 실패해야 하는 곳 */
			target = seek_limit(s) + rnd(s, 1, BLCKSZ);
			snprintf(s->lastop, sizeof(s->lastop), "seek beyond limit to " INT64_FORMAT,
					 target);
			if (BufFileSeek(s->f, (int) (target / SEGSIZE),
							(pgoff_t) (target % SEGSIZE), SEEK_SET) != EOF)
				FAIL(s, "seek beyond the last segment succeeded");
			op_tell(s);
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
	}
	op_verify(s);
}

/*
 * test_spill_buffile_stress(seed, nops, kind, boundary)
 *
 * 임시 파일(kind 0)이나 fileset 파일(kind 1)에 무작위 동작 nops개를
 * 실행한다.  boundary가 없으면 동작은 처음 WINDOW 바이트 안에 머물고,
 * boundary가 있으면 파일이 먼저 거의 꽉 찬 세그먼트를 얻고 동작은 그
 * 세그먼트의 끝 근처에 머문다.  'ok'를 반환하거나, 실패한 스텝을 지목하는
 * 에러를 일으킨다.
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

/* 메모리 컨텍스트와 그 자식들에서 사용 중인 바이트 */
static int64
context_used(MemoryContext cxt)
{
	MemoryContextCounters c;

	MemoryContextMemConsumed(cxt, &c);
	return (int64) (c.totalspace - c.freespace);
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
	bool		write_kept,
				read_kept;

	InitMaterializedSRF(fcinfo, 0);

	put_check(rsinfo, "hole_in_segment_reads_zero", check_hole_in_segment());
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
