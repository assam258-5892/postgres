/*--------------------------------------------------------------------------
 *
 * test_spill.c
 *		임시 파일로 스필하는 코드인 BufFile과 tuplestore에 대한 스트레스
 *		테스트와 의미 검사.
 *
 * test_spill_buffile_stress()는 무작위 연산으로 BufFile을 구동하고, 모든
 * 결과를 메모리 내 모델과 대조해 검사한다.
 *
 * test_spill_buffile_semantics()는 고정된 BufFile 케이스와 스필한 tuplestore의
 * seek을 검사하고, 각각이 성립하는지 보고한다.
 *
 * test_spill_tuplestore_stress()는 같은 무작위 호출을 메모리에 머무는
 * tuplestore와 스필하는 tuplestore에 적용하고, 모든 결과가 일치하는지
 * 검사한다.
 *
 * test_spill_tuplestore_failed_put()은 temp_file_limit에 걸려 put이 실패한
 * 뒤에도 tuplestore를 계속 사용할 수 있는지 검사한다.
 *
 * test_spill_tuplestore_buffers()는 스필한 tuplestore의 파일이 유지하고 쓰는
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

/* 스트레스 테스트가 두는 점유의 최대 수 */
#define MAXHOLDS	16

typedef struct BufFileSpillStress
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
	bool		use_stones;		/* 걷기가 버퍼 둘에 머문다 */
	int64		heldblks[MAXHOLDS]; /* 점유된 블록들, 점유마다 항목 하나 */
	int			nheldblks;

	pg_prng_state rng;
	int			opno;
	char		lastop[128];
	uint8	   *wbuf;
	uint8	   *rbuf;
} BufFileSpillStress;

/* 내용이 위치에 따라 달라지므로, 잘못 놓인 데이터가 드러난다 */
static inline uint8
pattern_byte(uint32 seed, int64 p)
{
	return (uint8) (seed * 131 + p * 7 + (p >> 9) + (p >> 30) * 13);
}

static inline uint8
m_byte(BufFileSpillStress *s, int64 p)
{
	return p < s->base ? pattern_byte(0, p) : s->data[p - s->base];
}

static int64
rnd(BufFileSpillStress *s, int64 lo, int64 hi)
{
	if (hi <= lo)
		return lo;
	return lo + (int64) pg_prng_uint64_range(&s->rng, 0, hi - lo);
}

static int64
rnd_len(BufFileSpillStress *s, int64 maxlen)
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
rnd_pos(BufFileSpillStress *s)
{
	int64		hi = s->size;
	int64		p;

	switch (rnd(s, 0, 5))
	{
		case 0:
			/* 어디서나 같은 난수열이 나오도록 문장마다 한 번씩만 뽑는다 */
			p = (rnd(s, s->base, hi) / BLCKSZ) * BLCKSZ;
			p += rnd(s, -2, 2);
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
do_seek(BufFileSpillStress *s, int64 target)
{
	if (BufFileSeek(s->f, (int) (target / SEGSIZE), (pgoff_t) (target % SEGSIZE),
					SEEK_SET) != 0)
		FAIL(s, "seek to " INT64_FORMAT " failed", target);
	s->pos = target;
}

static void
write_len(BufFileSpillStress *s, int64 len)
{
	uint32		seed = (uint32) rnd(s, 1, 1000000);

	snprintf(s->lastop, sizeof(s->lastop), "write " INT64_FORMAT " at " INT64_FORMAT,
			 len, s->pos);
	for (int64 i = 0; i < len; i++)
		s->wbuf[i] = s->data[s->pos + i - s->base] = pattern_byte(seed, s->pos + i);
	BufFileWrite(s->f, s->wbuf, len);
	s->pos += len;
	/* 끝 너머 위치에서 0바이트를 써도 파일은 늘어나지 않는다 */
	if (len > 0)
		s->size = Max(s->size, s->pos);
}

static void
op_write(BufFileSpillStress *s)
{
	write_len(s, rnd_len(s, s->base + WINDOW - s->pos));
}

static void
read_len(BufFileSpillStress *s, int64 len)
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
op_read(BufFileSpillStress *s)
{
	read_len(s, rnd_len(s, MAXIO));
}

/* window가 허용하는 만큼, 한 블록보다 긴 연속된 읽기나 쓰기 */
static void
op_wide_run(BufFileSpillStress *s)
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

/* 'size'로의 잘라내기가 없애는 블록의 점유를 잊는다 */
static void
forget_holds_from(BufFileSpillStress *s, int64 size)
{
	int			n = 0;

	for (int i = 0; i < s->nheldblks; i++)
	{
		if (s->heldblks[i] * BLCKSZ < size)
			s->heldblks[n++] = s->heldblks[i];
	}
	s->nheldblks = n;
}

/*
 * 파일의 버퍼 수를 줄이거나, 현재 블록을 점유하거나, 점유를 내려놓거나, 블록을
 * 점유했던 위치나 점유한 것이 없던 위치처럼 걷기를 시작한다
 */
static void
op_buffers(BufFileSpillStress *s)
{
	int			n = (int) rnd(s, 1, 16);
	int			what = (int) rnd(s, s->fixedbufs ? 4 : 0, 7);
	int64		blk = BufFileTellBlock(s->f);
	int			k = s->nheldblks > 0 ? (int) rnd(s, 0, s->nheldblks - 1) : -1;

	if (what < 4)
	{
		snprintf(s->lastop, sizeof(s->lastop), "limit buffers %d", n);
		BufFileLimitBuffers(s->f, n);
	}
	else if (what < 6 && s->nheldblks < MAXHOLDS)
	{
		blk = rnd(s, 0, 1) == 0 ? blk : BufFileRestBlock(s->f);
		snprintf(s->lastop, sizeof(s->lastop), "hold block %d", (int) blk);
		if (BufFileHoldBlock(s->f, blk))
			s->heldblks[s->nheldblks++] = blk;
	}
	else if (k >= 0)
	{
		bool		walk = what == 7;

		blk = s->heldblks[k];
		s->heldblks[k] = s->heldblks[--s->nheldblks];
		snprintf(s->lastop, sizeof(s->lastop), "%s block %d",
				 walk ? "start walk from held" : "unhold", (int) blk);
		BufFileUnholdBlock(s->f, blk);
		if (walk)
			BufFileStartWalk(s->f, blk);
	}
	else
	{
		snprintf(s->lastop, sizeof(s->lastop), "start walk");
		BufFileStartWalk(s->f, -1);
	}
}

static void
op_tell(BufFileSpillStress *s)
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
seek_limit(BufFileSpillStress *s)
{
	return s->size > 0 ? ((s->size - 1) / SEGSIZE + 1) * SEGSIZE : SEGSIZE;
}

static void
op_seek(BufFileSpillStress *s)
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
op_verify(BufFileSpillStress *s)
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
op_fileset(BufFileSpillStress *s)
{
	if (!s->readonly && rnd(s, 0, 2) == 0)
	{
		int64		target = rnd_pos(s);

		snprintf(s->lastop, sizeof(s->lastop), "truncate to " INT64_FORMAT, target);
		BufFileTruncateFileSet(s->f, (int) (target / SEGSIZE),
							   (pgoff_t) (target % SEGSIZE));
		forget_holds_from(s, target);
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
		s->nheldblks = 0;
		if (s->use_stones)
			BufFileUseSteppingStones(s->f);
		s->readonly = rdonly;
		do_seek(s, save);
	}
}

/* 실패한 쓰기를 되돌릴 때처럼 임시 파일을 잘라 줄인다 */
static void
op_truncate_temp(BufFileSpillStress *s)
{
	int64		target = rnd_pos(s);

	snprintf(s->lastop, sizeof(s->lastop), "truncate temporary to " INT64_FORMAT,
			 target);
	BufFileTruncatePos(s->f, target);
	forget_holds_from(s, target);
	memset(s->data + (target - s->base), 0, s->size - target);
	s->size = target;
	s->pos = Min(s->pos, target);
}

/* fileset 파일을 내보내며, 이로써 파일은 읽기 전용이 된다 */
static void
op_export(BufFileSpillStress *s)
{
	if (s->kind != 1 || s->readonly)
		return;
	snprintf(s->lastop, sizeof(s->lastop), "export");
	BufFileExportFileSet(s->f);
	s->readonly = true;
}

static void
stress_one(BufFileSpillStress *s, int nops)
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
		else
			op_buffers(s);
	}
	op_verify(s);
}

/*
 * test_spill_buffile_stress(seed, nops, kind, boundary)
 *
 * 임시 파일(kind 0)이나 fileset 파일(kind 1)에 무작위 연산 nops개를 실행한다.
 * boundary가 없으면 연산은 처음 WINDOW 바이트 안에 머물고, boundary가 있으면
 * 먼저 파일에 세그먼트 하나를 거의 다 채우고 연산은 그 세그먼트의 끝 근처에
 * 머문다.  홀수 시드는 파일의 버퍼 수를 결코 낮추지 않으며, 시드 두 쌍마다 한
 * 쌍은 스톤 위를 걷는다.  'ok'를 반환하거나, 실패한 스텝을 지목하는 오류를
 * 일으킨다.
 */
PG_FUNCTION_INFO_V1(test_spill_buffile_stress);
Datum
test_spill_buffile_stress(PG_FUNCTION_ARGS)
{
	int64		seed = PG_GETARG_INT64(0);
	int32		nops = PG_GETARG_INT32(1);
	int32		kind = PG_GETARG_INT32(2);
	bool		boundary = PG_GETARG_BOOL(3);
	BufFileSpillStress s;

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

	/* 시드 두 쌍마다 한 쌍은 스톤 위를 걷는다 */
	s.use_stones = (seed / 2) % 2 != 0;
	if (s.use_stones)
		BufFileUseSteppingStones(s.f);

	/* fileset의 파일은 오류 뒤에도 남으므로, 오류에서도 삭제한다 */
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

/* 서브트랜잭션 안에서 실행해, 한 바이트 쓰기가 오류를 일으키는지 여부 */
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
 * 여러 블록에 걸친 레코드를 차례로 쓰고 나서 읽을 때, 처음 두 레코드가 차지한
 * 것, 곧 기본 설정의 버퍼 둘보다 더 많은 버퍼 메모리가 필요하지 않은지 여부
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

	f = temp_file_with_extra(1);
	BufFileWrite(f, rec, 20000);
	BufFileWrite(f, rec, 20000);
	base = context_used(cxt);
	for (int i = 0; i < 40; i++)
		BufFileWrite(f, rec, 20000);
	*write_kept = context_used(cxt) - base < BLCKSZ;

	BufFileSeek(f, 0, 0, SEEK_SET);
	BufFileReadExact(f, rec, 20000);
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
 * 두 번째 세그먼트까지 있는 임시 파일을 첫 번째 세그먼트 안까지 잘라 줄이면
 * 자른 지점 앞의 데이터는 남는다.  두 번째 세그먼트를 다시 써도 그 지점 뒤의
 * 데이터는 되살아나지 않는다.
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
	BufFileTruncatePos(f, SEGSIZE - 2);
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
			BufFileSeek(f, 0, (pgoff_t) (boundary - 4), SEEK_SET) == 0 &&
			BufFileRead(f, buf, 8) == 8;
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
	/* SEEK_END인 BufFileSeek()은 세그먼트와 오프셋을 무시한다 */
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
		BufFileTruncatePos(f, SEGSIZE - 2);
		ok = ok && BufFileSize(f) == SEGSIZE - 2 &&
			BufFileTellPos(f) == SEGSIZE - 2;
		BufFileSeekPos(f, SEGSIZE - 4, SEEK_SET);
		ok = ok && BufFileRead(f, buf, 10) == 2 && all_zero(buf, 2);
	}
	BufFileClose(f);
	FileSetDeleteAll(&fs);

	/* 위치를 지정해 잘라 줄인 임시 파일 */
	f = BufFileCreateTemp(false);
	BufFileWrite(f, "0123456789", 10);
	BufFileTruncatePos(f, 4);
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

	BufFileTruncatePos(f, 100);
	ok = tell_pos(f) == 100 && reads_as(f, 0, 100, "0123456789", 10, NULL, 0);
	BufFileWrite(f, "y", 1);
	ok = ok && reads_as(f, 0, 101, "0123456789", 10, "y", 1);
	BufFileTruncatePos(f, 50);
	ok = ok && reads_as(f, 0, 50, "0123456789", 10, NULL, 0);
	BufFileTruncatePos(f, 5);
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

	BufFileTruncatePos(f, 3 * BLCKSZ);
	ok = tell_pos(f) == 3 * BLCKSZ &&
		reads_as(f, 0, 3 * BLCKSZ, "0123456789", 10, NULL, 0);
	BufFileClose(f);

	f = file_with_hole();
	BufFileWrite(f, "yz", 2);
	BufFileTruncatePos(f, 3 * BLCKSZ + 1);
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
	BufFileTruncatePos(f, 70);
	ok = reads_as(f, 0, 70, data, 70, NULL, 0);
	BufFileTruncatePos(f, 20);
	ok = ok && reads_as(f, 0, 20, data, 20, NULL, 0);
	BufFileClose(f);

	f = BufFileCreateTemp(false);
	write_out(f, 0, 0, data, 100);
	seek_to(f, 100);
	BufFileWrite(f, data, 50);
	BufFileTruncatePos(f, 80);
	ok = ok && reads_as(f, 0, 80, data, 80, NULL, 0);
	BufFileClose(f);
	return ok;
}

/* 꽉 찬 세그먼트의 끝 주변에서의 자르기 */
static bool
check_truncate_temp_segment_end(void)
{
	BufFile    *f;
	bool		ok = true;

	/* 끝에서 */
	f = BufFileCreateTemp(false);
	write_out(f, 0, (pgoff_t) (SEGSIZE - 5), "0123456789", 10);
	BufFileSeekPos(f, SEGSIZE, SEEK_SET);
	BufFileTruncatePos(f, SEGSIZE);
	ok = ok && tell_pos(f) == SEGSIZE;
	BufFileWrite(f, "ab", 2);
	ok = ok && reads_as(f, SEGSIZE - 5, 7, "01234ab", 7, NULL, 0);
	BufFileClose(f);

	/* 그 너머에서 */
	f = BufFileCreateTemp(false);
	write_out(f, 0, (pgoff_t) (SEGSIZE - 5), "0123456789", 10);
	BufFileTruncatePos(f, SEGSIZE + 3);
	ok = ok && reads_as(f, SEGSIZE - 5, 8, "01234567", 8, NULL, 0);
	BufFileClose(f);

	/* 끝을 가로지르는 아직 내려쓰지 않은 데이터 안으로, 그다음 그 앞으로 */
	f = BufFileCreateTemp(false);
	seek_to(f, SEGSIZE - 10);
	BufFileWrite(f, "0123456789abcdefghij", 20);
	BufFileTruncatePos(f, SEGSIZE + 5);
	ok = ok && reads_as(f, SEGSIZE - 10, 15, "0123456789abcde", 15, NULL, 0);
	BufFileTruncatePos(f, SEGSIZE - 20);
	ok = ok && tell_pos(f) == SEGSIZE - 20 &&
		reads_as(f, SEGSIZE - 25, 5, NULL, 0, NULL, 0);
	BufFileClose(f);
	return ok;
}

/*
 * 아직 내려쓰지 않았고 세그먼트의 끝에 걸친 데이터의 중간에서 fileset 파일을
 * 잘라 줄이면 파일은 그 길이로 남는다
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
 * 많은 행을 담은 스필한 저장소에서의 seek: 세 읽기 포인터가 차례로 멀리 떨어진
 * 행에 닿고, 포인터 2는 포인터 1 바로 다음에 닿으며, 올바른 키를 다시 읽어야
 * 한다.
 */
static bool
check_index_seeks(void)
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
 * 역방향 스캔이 없어 색인 파일이 없는 스필한 저장소에서의 seek: 세 읽기
 * 포인터가 번갈아 행들을 앞으로 건너가며, 목표가 뒤에 있으면 처음부터 다시
 * 시작한다.
 */
static bool
check_forward_seeks(void)
{
	int			eflags = EXEC_FLAG_REWIND;
	int64		nrows = 300000;
	int64		at[3] = {0, 0, 0};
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
	ts = tuplestore_begin_heap(false, false, 64);
	tuplestore_set_eflags(ts, eflags);
	for (int p = 1; p < 3; p++)
		(void) tuplestore_alloc_read_pointer(ts, eflags);
	slot = MakeSingleTupleTableSlot(desc, &TTSOpsMinimalTuple);
	for (int64 i = 0; i < nrows; i++)
	{
		values[0] = Int64GetDatum(i);
		tuplestore_putvalues(ts, desc, values, nulls);
	}

	for (int64 k = 0; ok && k < 60; k++)
	{
		int			p = k % 3;
		int64		target = (k * 7919) % nrows;

		tuplestore_select_read_pointer(ts, p);
		if (target < at[p])
			tuplestore_rescan(ts);
		ok = tuplestore_seek(ts, target) &&
			tuplestore_gettupleslot(ts, true, false, slot) &&
			DatumGetInt64(slot_getattr(slot, 1, &isnull)) == target;
		at[p] = target + 1;
	}

	/* 마지막 행 뒤에서는 읽히는 것이 없다; 그다음 EOF, 그 너머로는 seek 불가 */
	ok = ok && tuplestore_seek(ts, nrows) &&
		!tuplestore_gettupleslot(ts, true, false, slot);
	tuplestore_rescan(ts);
	ok = ok && tuplestore_seek(ts, nrows + 1) &&
		tuplestore_tell(ts) == nrows + 1 &&
		!tuplestore_gettupleslot(ts, true, false, slot);
	ok = ok && !tuplestore_seek(ts, nrows + 2);

	ExecDropSingleTupleTableSlot(slot);
	tuplestore_end(ts);
	return ok;
}

/*
 * 1GB 세그먼트의 끝 근처에 쓰는 검사는 파일이 sparse가 아닌 곳에서 그만큼
 * 디스크가 필요하므로 'segments'가 참일 때만 돈다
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
	put_check(rsinfo, "tuplestore_seeks_by_index", check_index_seeks());
	put_check(rsinfo, "tuplestore_seeks_forward", check_forward_seeks());
	return (Datum) 0;
}

/*
 * Tuplestore 스트레스.  두 저장소가 같은 호출을 받는다: ts[0]은 모든 것을
 * 메모리에 두고 ts[1]은 몇 블록 뒤에 스필하므로, 한쪽의 모든 결과는 다른 쪽의
 * 결과와 같아야 한다.  행은 키와, 길이와 바이트가 키에서 정해지는 페이로드를
 * 가진다.
 */
#define TS_MEM_KB	(1024 * 1024)
#define TS_SPILL_KB 64
#define TS_NPTRS	4
#define TS_MAXBYTES ((int64) 64 * 1024 * 1024)

typedef struct TupstoreSpillStress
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
} TupstoreSpillStress;

static int64
ts_rnd(TupstoreSpillStress *t, int64 lo, int64 hi)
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
ts_backward_ok(TupstoreSpillStress *t)
{
	return !t->trimming && (t->eflags[t->active] & EXEC_FLAG_BACKWARD) != 0;
}

static void
ts_put(TupstoreSpillStress *t)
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
ts_slot_key(TupstoreSpillStress *t, int i)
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
ts_get(TupstoreSpillStress *t)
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
ts_move(TupstoreSpillStress *t)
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
ts_seek(TupstoreSpillStress *t)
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
ts_pointer(TupstoreSpillStress *t)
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
		/* 좁은 행에서는 초기에만 한다. 아니면 저장소가 결코 스필하지 않는다 */
		if (!t->trimming || (t->narrow && t->nextkey >= 500))
			return;
		snprintf(t->lastop, sizeof(t->lastop), "trim");
		for (int i = 0; i < 2; i++)
			tuplestore_trim(t->ts[i]);
	}
}

static void
ts_compare_state(TupstoreSpillStress *t)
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
 * 비워지므로, 스필한 저장소는 파일 크기에 비해 많은 행을 얻는다.
 * tuplestore_trim()은 메모리에 있는 저장소에만 작용하므로, trim하는 시드는
 * 역방향으로 이동하지 않는다.  나머지 시드는 읽기 포인터에 무작위 BACKWARD 및
 * REWIND 플래그를 주고 trim하지 않는다.
 */
PG_FUNCTION_INFO_V1(test_spill_tuplestore_stress);
Datum
test_spill_tuplestore_stress(PG_FUNCTION_ARGS)
{
	int64		seed = PG_GETARG_INT64(0);
	int32		nops = PG_GETARG_INT32(1);
	int32		maxwidth = PG_GETARG_INT32(2);
	TupstoreSpillStress t;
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
	{
		bool		backward;

		if (t.trimming)
		{
			t.eflags[p] = 0;
			continue;
		}
		backward = ts_rnd(&t, 0, 1) != 0;
		t.eflags[p] = (backward ? EXEC_FLAG_BACKWARD : 0) |
			(ts_rnd(&t, 0, 1) ? EXEC_FLAG_REWIND : 0);
	}

	t.desc = CreateTemplateTupleDesc(2);
	TupleDescInitEntry(t.desc, 1, "k", INT8OID, -1, 0);
	TupleDescInitEntry(t.desc, 2, "p", TEXTOID, -1, 0);
	TupleDescFinalize(t.desc);

	for (int i = 0; i < 2; i++)
	{
		t.ts[i] = tuplestore_begin_heap(false, false,
										i == 0 ? TS_MEM_KB : TS_SPILL_KB);
		tuplestore_set_eflags(t.ts[i], t.eflags[0]);
		/* 시드 여덟 개씩 번갈아, WindowAgg의 저장소처럼 징검다리로 걷는다 */
		if ((seed / 8) % 2 == 0)
			tuplestore_use_stepping_stones(t.ts[i]);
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

	/* 실행이 한 번도 스필하지 않았으면, 스필이 시험되도록 행을 더 put한다 */
	while (!spilled)
	{
		ts_put(&t);
		ts_compare_state(&t);
		spilled = !tuplestore_in_memory(t.ts[1]);
	}

	for (int i = 0; i < 2; i++)
	{
		ExecDropSingleTupleTableSlot(t.slot[i]);
		tuplestore_end(t.ts[i]);
	}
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
			/* 여기서 기다리는 실패만 예상된 것이다 */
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
 * temp_file_limit을 넘는 put 뒤에도 저장소는 이전 그대로 계속 사용할 수
 * 있으며, 바로 뒤에 비워도 마찬가지다.  put은 덤프 전에 거부되거나,
 * 'spilled'이면 파일에 쓰는 도중에 실패한다.  'trimmed'이면 저장소는 뒤로 갈
 * 수 없고, 덤프가 거부될 때 메모리에 trim된 행을 가지고 있다.  'backward'가
 * 아니면 스필한 저장소에 색인 파일이 없다.  검사가 실패하면 오류를 일으키고,
 * 그렇지 않으면 true를 반환한다.
 */
PG_FUNCTION_INFO_V1(test_spill_tuplestore_failed_put);
Datum
test_spill_tuplestore_failed_put(PG_FUNCTION_ARGS)
{
	bool		spilled = PG_GETARG_BOOL(0);
	bool		trimmed = PG_GETARG_BOOL(1);
	bool		backward = PG_GETARG_BOOL(2) && !trimmed;
	int			eflags = trimmed ? 0 :
		(backward ? EXEC_FLAG_BACKWARD : 0) | EXEC_FLAG_REWIND;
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

	ts = tuplestore_begin_heap(backward, false, 64);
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

	/* 16kB는 덤프를 거부하고, 1MB는 스필한 파일이 먼저 커지게 둔다 */
	row = ts_put_until_failure(ts, desc, values, nulls, slot, row,
							   spilled ? "1024" : "16", &back);

	/* 끝에 있던 포인터는 여전히 같은 행을 뒤에 두고 있다 */
	if (backward)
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
		if (backward)
		{
			(void) tuplestore_skiptuples(ts, 20000, false);
			ts_expect_row(ts, slot, false, 9999);
		}
		tuplestore_select_read_pointer(ts, 1);
		tuplestore_rescan(ts);
		(void) tuplestore_skiptuples(ts, 45000, true);
		ts_expect_row(ts, slot, true, 45000);
	}

	/* 실패한 put 직후에 저장소를 비워도 역시 계속 사용할 수 있다 */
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
 * work_mem 64kB와 기본으로 받는 풀(tuplestore.c 참조)을 쓰는 스필한
 * tuplestore에 대한 버퍼 검사.  행 k는 키 k를 가지며, 읽은 모든 행은 그
 * 포인터가 기대하는 키와 대조해 검사한다.
 */
typedef struct TupstoreSpillBuf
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
	bool		index;			/* 역방향이 있어 색인 파일로도 스필 */
	bool		bad;
} TupstoreSpillBuf;

static void
tsb_begin(TupstoreSpillBuf *b, int eflags, int nptrs, int width)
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
	b->index = (eflags & EXEC_FLAG_BACKWARD) != 0;
	b->ts = tuplestore_begin_heap((eflags & EXEC_FLAG_BACKWARD) != 0, false, 64);
	tuplestore_set_eflags(b->ts, eflags);
	for (int i = 1; i < nptrs; i++)
		(void) tuplestore_alloc_read_pointer(b->ts, eflags);
	b->slot = MakeSingleTupleTableSlot(b->desc, &TTSOpsMinimalTuple);
}

static void
tsb_put(TupstoreSpillBuf *b, int64 n)
{
	for (int64 i = 0; i < n; i++)
	{
		/* 끝을 넘은 포인터는 활성이 아니면 이제 새 행을 다음에 읽게 된다 */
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
tsb_read(TupstoreSpillBuf *b, int p, bool forward, int64 n)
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
tsb_read_cost(TupstoreSpillBuf *b, int p, bool forward, int64 n)
{
	int64		before = pgBufferUsage.temp_blks_read;

	(void) tsb_read(b, p, forward, n);
	return pgBufferUsage.temp_blks_read - before;
}

static void
tsb_seek(TupstoreSpillBuf *b, int p, int64 row)
{
	tuplestore_select_read_pointer(b->ts, p);
	b->active = p;
	if (!tuplestore_seek(b->ts, row))
		b->bad = true;
	b->pos[p] = row;
	b->eof[p] = false;
}

static void
tsb_copy(TupstoreSpillBuf *b, int from, int to)
{
	tuplestore_copy_read_pointer(b->ts, from, to);
	b->pos[to] = b->pos[from];
	b->eof[to] = b->eof[from];
}

/*
 * 색인 파일의 바이트 수.  색인은 행마다 항목 하나와 끝을 위한 항목 하나를
 * 가진다.  저장소에 색인이 없으면 0
 */
static int64
tsb_index_size(TupstoreSpillBuf *b)
{
	return b->index ? (b->nextkey + 1) * (int64) sizeof(int64) : 0;
}

/* 저장소가 스필하는 파일 수 */
static int
tsb_files(TupstoreSpillBuf *b)
{
	return b->index ? 2 : 1;
}

/* 데이터 파일과 (있다면) 색인 파일이 담을 블록 수, 블록마다 한 번씩 쓴 경우 */
static int64
tsb_blocks(TupstoreSpillBuf *b)
{
	bool		used_disk;
	int64		size;
	int64		idx = tsb_index_size(b);

	tuplestore_get_stats(b->ts, &used_disk, &size);
	return (size - idx + BLCKSZ - 1) / BLCKSZ + (idx + BLCKSZ - 1) / BLCKSZ;
}

/* 저장소를 끝낸다. 읽은 행이 하나라도 기대한 것이 아니면 false */
static bool
tsb_end(TupstoreSpillBuf *b)
{
	bool		ok = !b->bad;

	ExecDropSingleTupleTableSlot(b->slot);
	tuplestore_end(b->ts);
	pfree(b->pos);
	pfree(b->eof);
	return ok;
}

/*
 * 포인터 1은 행 'rest'에서 쉬고, 'pass'이면 포인터 0이 4000행을 모두
 * 읽는다.  그 뒤 포인터 1이 한 행을 더 읽는 데 드는 블록 수를 반환하며,
 * 잘못된 행이면 -1을 반환한다.
 */
static int64
idle_pointer_reads(int64 rest, bool pass)
{
	TupstoreSpillBuf b;
	int64		n;

	tsb_begin(&b, EXEC_FLAG_REWIND, 2, 100);
	tsb_put(&b, 4000);
	(void) tsb_read(&b, 1, true, rest);
	if (pass)
		(void) tsb_read(&b, 0, true, 4000);
	n = tsb_read_cost(&b, 1, true, 1);
	return tsb_end(&b) ? n : -1;
}

/* 다른 포인터가 훑고 지나가는 동안 쉬는 포인터는 자기 블록을 유지한다 */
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
 * 쉬는 포인터 네 개는 자기 블록을 유지하며, 그중 하나는 아직 쓰이고
 * 있는 마지막 블록에 있다.  그 동안 포인터 0은 파일을 훑고 지나갔다가
 * 되돌아온다.
 */
static bool
check_idle_pointers_keep_blocks(void)
{
	TupstoreSpillBuf b;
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
	TupstoreSpillBuf b;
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
 * 끝보다 300행 뒤처진 포인터는 각 블록을 한 번 읽으며, 그 동안 다른 포인터는
 * 각 행을 추가되는 대로 읽는다
 */
static bool
check_lagging_reader_reads_once(void)
{
	TupstoreSpillBuf b;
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
 * 그룹을 다시 읽는다.  어떤 블록도 두 번 쓰이지 않으며, 각 파일의 마지막
 * 블록은 아직 버퍼에 있다.
 */
static bool
check_mark_at_end_restore(void)
{
	TupstoreSpillBuf b;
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
	return written <= blocks - tsb_files(&b) && tsb_end(&b);
}

/*
 * 스크롤 커서는 행이 하나 추가될 때마다 끝에서 방향을 바꾼다.  3kB 행은
 * 몇 행마다 블록 경계를 넘는다.  어떤 블록도 두 번 쓰이지 않으며, 각
 * 파일의 마지막 블록은 아직 버퍼에 있다.
 */
static bool
check_turn_at_end_written_once(void)
{
	TupstoreSpillBuf b;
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
	return written <= tsb_blocks(&b) - tsb_files(&b) && tsb_end(&b);
}

/*
 * 끝에 마크된 머지 조인의 내부 쪽은 마크 뒤에 추가된 몇 행을 파일을 읽지
 * 않고 다시 읽는다
 */
static bool
check_mark_at_frontier(void)
{
	TupstoreSpillBuf b;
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
 * 다른 포인터가 파일을 재스캔하는 동안 쉬는 포인터는 자기 블록을
 * 유지한다
 */
static bool
check_rescan_keeps_block(void)
{
	TupstoreSpillBuf b;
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
 * 쉬는 포인터들은 다른 포인터가 파일 곳곳으로, 그들의 블록 안으로도
 * seek하는 동안 자기 블록을 유지한다
 */
static bool
check_seek_keeps_idle_blocks(void)
{
	TupstoreSpillBuf b;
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
 * WindowAgg처럼, 포인터 p가 끝보다 lag[p]행 뒤처져 읽는 동안 행이 추가된다
 */
static bool
interleaved_writes_ok(int eflags, int nptrs, const int *lag, int width,
					  int64 rows)
{
	TupstoreSpillBuf b;
	int64		w0 = pgBufferUsage.temp_blks_written;
	int64		r0 = pgBufferUsage.temp_blks_read;
	int64		written;
	int64		read;
	int64		idle;
	int64		blocks;

	/* 포인터 nptrs는 아무것도 읽지 않고 파일 중간쯤에서 쉰다 */
	tsb_begin(&b, eflags, nptrs + 1, width);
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
	 * 어떤 블록도 두 번 쓰이지 않으며, 각 파일의 마지막 블록은 아직 버퍼에
	 * 있다.  각 읽는 쪽은 각 블록을 최대 한 번 읽는다.  쉬는 포인터는 자기
	 * 블록을 유지하며, 그 다음 행이 블록보다 넓어 파일에서 읽히는 경우만
	 * 예외다.
	 */
	return written <= blocks - tsb_files(&b) && read <= nptrs * blocks &&
		(width >= BLCKSZ || idle == 0) && tsb_end(&b);
}

static bool
check_write_end_written_once(void)
{
	static const int lag_far[] = {300, 900};
	static const int lag_near[] = {0, 300};
	static const int lag_close[] = {10, 0};
	static const int lag_same[] = {300, 300};

	int			back = EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND;

	return interleaved_writes_ok(EXEC_FLAG_REWIND, 2, lag_far, 100, 6000) &&
		interleaved_writes_ok(EXEC_FLAG_REWIND, 2, lag_near, 100, 6000) &&
		interleaved_writes_ok(EXEC_FLAG_REWIND, 2, lag_close, 100, 6000) &&
		interleaved_writes_ok(EXEC_FLAG_REWIND, 2, lag_same, 100, 6000) &&
		interleaved_writes_ok(EXEC_FLAG_REWIND, 2, lag_near, 20000, 300) &&
		interleaved_writes_ok(back, 2, lag_near, 100, 6000);
}

/*
 * 포인터 1이 'skip1'행 뒤로 이동한 뒤, 4000행의 끝에서 'steps'번 뒤로
 * 이동하며 읽은 블록 수.  포인터 0과 1이 번갈아 이동하며, nptrs가 1이면
 * 포인터 1 혼자 이동한다.  포인터 0은 이전 읽기에서 버퍼에 남은 블록이
 * 없도록 먼저 처음까지 거꾸로 읽고 다시 정방향으로 읽는다.  *blocks는
 * 블록 단위의 파일 크기이다.  잘못된 행이면 PG_INT64_MAX.
 */
static int64
backward_reads(int nptrs, int64 skip1, int64 steps, int64 *blocks)
{
	TupstoreSpillBuf b;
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
	return tsb_end(&b) ? before : PG_INT64_MAX;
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

	return alone <= span && alone0 <= span &&
		backward_reads(2, 1500, 1500, &blocks) <= alone + alone0 + 3 &&
		backward_reads(2, 30, 1500, &blocks) <= 2 * span + 2 &&
		backward_reads(2, 0, 1500, &blocks) <= alone0 + 2;
}

/*
 * 두 블록보다 넓은 행을 두 포인터가 번갈아 정방향으로 읽어도, 각자 혼자일 때를
 * 합친 것보다 더 많은 블록을 읽지 않는다
 */
static bool
check_wide_rows_in_turn(void)
{
	int64		alone[2] = {0, 0};
	int64		both;

	for (int p = 0; p < 3; p++)
	{
		TupstoreSpillBuf b;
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
	TupstoreSpillBuf b;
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
 * 포인터 하나가 쉴 때, 블록 순서와 다르게 포인터들을 방문하면 많아야 세
 * 블록을 읽는다.  이 세 블록은 어느 포인터도 쉬지 않는 블록에 놓인 다음
 * 행들을 위한 것이다.
 */
static bool
check_many_pointers_keep_blocks(void)
{
	TupstoreSpillBuf b;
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

	/* 100바이트 행, 블록당 약 70개: 포인터 p는 블록 p에서 쉰다 */
	tsb_begin(&b, EXEC_FLAG_REWIND, 300, 100);
	tsb_put(&b, 300 * 70);
	for (int p = 0; p < 300; p++)
		(void) tsb_read(&b, p, true, (int64) p * 70 + 1);
	reads = 0;
	for (int p = 0; p < 300; p++)
		reads += tsb_read_cost(&b, p * 97 % 300, true, 1);
	return tsb_end(&b) && reads <= 3;
}

/*
 * 점유가 없으면 파일의 풀은 temp_file_extra_buffers보다 하나 많은 버퍼에, 또는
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
		int			spare = c == 2 ? 1 : extra + 1;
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
 * 점유된 버퍼 다섯 개와 그 밖의 버퍼 네 개에 대한 BufFileLimitBuffers()는
 * 하나가 남을 때까지 풀의 끝에서부터 점유되지 않은 버퍼를 해제하며, 점유된
 * 버퍼에서 멈춘다.  점유된 블록은 자기 버퍼를 유지한다.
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
		 * c = 1이면 점유 전에 풀이 버퍼 네 개를 가지므로, 점유되지 않은 세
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
		ok = ok && pool_buffers(cxt, base) == 9;

		BufFileLimitBuffers(f, 1);
		ok = ok && pool_buffers(cxt, base) == 6 + 2 * c;
		for (int i = 20; i < 40; i++)
			(void) read_in_block(f, i);
		for (int i = 0; i < 20; i += 4)
			reads += read_in_block(f, i);
		ok = ok && reads == 0 && pool_buffers(cxt, base) == 6 + 2 * c;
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

	/* 블록 0, 4, 8, 12, 16을 점유하고 마지막은 두 번 점유한다: 버퍼 일곱 개 */
	for (int i = 0; i < 20; i += 4)
	{
		(void) read_in_block(f, i);
		ok = ok && BufFileHoldBlock(f, i);
	}
	ok = ok && BufFileHoldBlock(f, 16);
	for (int i = 20; i < 40; i++)
		(void) read_in_block(f, i);
	ok = ok && pool_buffers(cxt, base) == 7;

	/* 잘라내면 블록 12와 16이 없어진다; 다른 두 블록이 그 자리를 채운다 */
	BufFileTruncatePos(f, 10 * BLCKSZ);
	for (int i = 1; i < 3; i++)
	{
		(void) read_in_block(f, i);
		ok = ok && BufFileHoldBlock(f, i);
	}
	for (int i = 5; i < 8; i++)
		(void) read_in_block(f, i);
	ok = ok && pool_buffers(cxt, base) == 7;

	/* 여섯 번째 점유 블록은 버퍼를 더하고, 여섯 모두 아직 자기 버퍼에 있다 */
	(void) read_in_block(f, 3);
	ok = ok && BufFileHoldBlock(f, 3);
	(void) read_in_block(f, 5);
	for (int i = 0; i < 5; i++)
		reads += read_in_block(f, i);
	reads += read_in_block(f, 8);
	ok = ok && reads == 0 && pool_buffers(cxt, base) == 8;
	BufFileClose(f);
	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(cxt);
	return ok;
}

/*
 * 스톤을 쓰면 많은 블록을 걷는 걷기가 버퍼 두 개를 밟고 점유되지 않은 다른
 * 버퍼는 그대로 두는데, 가장 오래전에 사용된 버퍼 규칙만 있으면 그것들을 모두
 * 밀어낸다
 */
static bool
check_walk_spares_buffers(void)
{
	int64		reread[2];

	for (int stones = 0; stones < 2; stones++)
	{
		BufFile    *f = temp_file_with_extra(8);
		char		blk[BLCKSZ];
		int64		before;

		if (stones)
			BufFileUseSteppingStones(f);
		memset(blk, 'a', BLCKSZ);
		for (int i = 0; i < 40; i++)
			BufFileWrite(f, blk, BLCKSZ);
		for (int i = 0; i < 6; i++)
		{
			BufFileSeekBlock(f, i * 2);
			BufFileReadExact(f, blk, 100);
		}
		BufFileSeekBlock(f, 20);
		for (int i = 0; i < 19 * BLCKSZ / 1000; i++)
			BufFileReadExact(f, blk, 1000);
		before = pgBufferUsage.temp_blks_read;
		for (int i = 0; i < 6; i++)
		{
			BufFileSeekBlock(f, i * 2);
			BufFileReadExact(f, blk, 100);
		}
		reread[stones] = pgBufferUsage.temp_blks_read - before;
		BufFileClose(f);
	}
	return reread[0] == 6 && reread[1] == 0;
}

/* walk_rereads() 안에서: 'blk'를 점유했던 위치를 위한 BufFileStartWalk() */
#define START_WALK(blk)	(-(blk) - 2)

/*
 * 온전한 블록 40개짜리 파일을 여분 버퍼 'extra'개로 만들고 'walk'의 각 블록
 * 앞부분을 읽은 뒤, 'check'의 각 블록 앞부분을 읽을 때 읽은 블록 수.
 * 'walk'에서 -1은 블록을 점유하지 않았던 위치를 위한 BufFileStartWalk()이고,
 * START_WALK()는 블록을 점유했던 위치를 위한 것이다.
 */
static int64
walk_rereads(int extra, bool stones, const int *walk, int nwalk,
			 const int *check, int ncheck)
{
	BufFile    *f = temp_file_with_extra(extra);
	char		blk[BLCKSZ];
	int64		reads = 0;

	if (stones)
		BufFileUseSteppingStones(f);
	memset(blk, 'a', BLCKSZ);
	for (int i = 0; i < 40; i++)
		BufFileWrite(f, blk, BLCKSZ);
	for (int i = 0; i < nwalk; i++)
	{
		if (walk[i] < 0)
			BufFileStartWalk(f, -walk[i] - 2);
		else
			(void) read_in_block(f, walk[i]);
	}
	for (int i = 0; i < ncheck; i++)
		reads += read_in_block(f, check[i]);
	BufFileClose(f);
	return reads;
}

/*
 * 다른 버퍼에서 찾은 블록을 지나는 걷기는 스톤 둘을 두므로, 여전히 다른
 * 버퍼를 건드리지 않는다
 */
static bool
check_walk_passes_borrowed_block(void)
{
	int			spares[] = {0, 2, 4, 6, 8, 25};
	int			walk[6 + 19];

	for (int i = 0; i < 6; i++)
		walk[i] = spares[i];
	for (int i = 0; i < 19; i++)
		walk[6 + i] = 20 + i;
	return walk_rereads(8, false, walk, lengthof(walk), spares, 6) == 6 &&
		walk_rereads(8, true, walk, lengthof(walk), spares, 6) == 0;
}

/* 많은 블록을 뒤로 걷는 걷기도 다른 버퍼를 건드리지 않는다 */
static bool
check_backward_walk_spares_buffers(void)
{
	int			spares[] = {0, 2, 4, 6, 8, 10};
	int			walk[6 + 19];

	for (int i = 0; i < 6; i++)
		walk[i] = spares[i];
	for (int i = 0; i < 19; i++)
		walk[6 + i] = 38 - i;
	return walk_rereads(8, false, walk, lengthof(walk), spares, 6) == 6 &&
		walk_rereads(8, true, walk, lengthof(walk), spares, 6) == 0;
}

/* 되돌아와 밟은 스톤은 가장 새 스톤이 되므로 다음 미스가 건드리지 않는다 */
static bool
check_walk_steps_back(void)
{
	int			walk[] = {21, 22, 21, 20};
	int			check[] = {21};

	return walk_rereads(2, true, walk, lengthof(walk), check, 1) == 0;
}

/*
 * 점프는 떠난 블록을 캐시에 남기고 남은 스톤을 쓴다.  다음 스텝에는 자신이
 * 선 스톤만 있으므로, 캐시에서 가장 오래전에 사용된 버퍼를 쓴다.
 */
static bool
check_jump_takes_remaining_stone(void)
{
	int			jump[] = {20, 21, 22, 30};
	int			left[] = {22};
	int			taken[] = {21};
	int			after[] = {0, 2, 20, 21, 22, 30, 31};
	int			kept[] = {2, 22};
	int			oldest[] = {0};

	return walk_rereads(3, true, jump, lengthof(jump), left, 1) == 0 &&
		walk_rereads(3, true, jump, lengthof(jump), taken, 1) == 1 &&
		walk_rereads(3, false, jump, lengthof(jump), taken, 1) == 0 &&
		walk_rereads(3, true, after, lengthof(after), kept, 2) == 0 &&
		walk_rereads(3, true, after, lengthof(after), oldest, 1) == 1;
}

/* 캐시에서 찾은 블록으로 점프하면 그 블록을 지나갈 뿐이라 스톤이 아니다 */
static bool
check_jump_hit_is_borrowed(void)
{
	int			walk[] = {0, 5, 9, 5, 6, 7};
	int			check[] = {5};

	return walk_rereads(3, true, walk, lengthof(walk), check, 1) == 0;
}

/*
 * 블록을 점유했던 위치를 위해 시작한 걷기는, 그 블록이 이미 버퍼에 있었어도
 * 그것을 자기 블록으로 가지므로 자기 버퍼를 재사용하기 전에 캐시에서 버퍼
 * 하나를 가져간다; 점유한 것이 없던 위치를 위해 시작한 걷기는 둘을 가져간다
 */
static bool
check_new_walk_starts_own(void)
{
	int			own[] = {10, 5, 0, START_WALK(10), 10, 11, 12};
	int			none[] = {10, 5, 0, -1, 10, 11, 12};
	int			check[] = {5};

	return walk_rereads(3, true, own, lengthof(own), check, 1) == 0 &&
		walk_rereads(3, true, none, lengthof(none), check, 1) == 1 &&
		walk_rereads(3, false, own, lengthof(own), check, 1) == 1;
}

/*
 * BufFileStartWalk()는 이전 걷기의 스톤들을 캐시에 남긴다: 이전 걷기가
 * 점프했다면 스톤 하나를 가져갔겠지만, 새 걷기의 미스는 가져가지 않는다
 */
static bool
check_new_walk_spares_stones(void)
{
	int64		reads[2];

	for (int start = 0; start < 2; start++)
	{
		BufFile    *f = temp_file_with_extra(3);
		char		blk[BLCKSZ];

		BufFileUseSteppingStones(f);
		memset(blk, 'a', BLCKSZ);
		for (int i = 0; i < 40; i++)
			BufFileWrite(f, blk, BLCKSZ);
		(void) read_in_block(f, 0);
		(void) read_in_block(f, 20);
		(void) read_in_block(f, 21);
		BufFileSeekBlock(f, 30);
		if (start)
			BufFileStartWalk(f, -1);
		BufFileWrite(f, blk, 100);
		reads[start] = read_in_block(f, 20);
		BufFileClose(f);
	}
	return reads[0] == 1 && reads[1] == 0;
}

/*
 * 파일에서 곧바로 읽거나 파일에 곧바로 쓰는 온전한 블록도 걷기를 옮긴다.
 * 걷기에서 떨어진 읽기는 점프여서 떠난 블록을 캐시에 남긴다; 걷기 옆의 쓰기는
 * 스텝이어서 그 뒤에도 그 블록은 스톤이고 재사용된다.  어느 쪽이든 다음 미스는
 * 더 오래된 스톤을 재사용한다.
 */
static bool
check_direct_blocks_move_walk(void)
{
	int64		reads[2];

	for (int write = 0; write < 2; write++)
	{
		BufFile    *f = temp_file_with_extra(3);
		char		blk[BLCKSZ];

		BufFileUseSteppingStones(f);
		memset(blk, 'a', BLCKSZ);
		for (int i = 0; i < 40; i++)
			BufFileWrite(f, blk, BLCKSZ);
		(void) read_in_block(f, 0);
		(void) read_in_block(f, 20);
		(void) read_in_block(f, 21);
		BufFileSeekBlock(f, write ? 22 : 30);
		if (write)
			BufFileWrite(f, blk, BLCKSZ);
		else
			BufFileReadExact(f, blk, BLCKSZ);
		(void) read_in_block(f, write ? 23 : 31);
		(void) read_in_block(f, write ? 24 : 32);
		reads[write] = read_in_block(f, 21);
		reads[write] += 2 * read_in_block(f, 20);
		BufFileClose(f);
	}
	return reads[0] == 2 && reads[1] == 3;
}

/*
 * 더 오래된 스톤 위에 온전한 블록을 파일로 곧바로 쓰면 걷기는 그 스톤에 서고
 * 그것이 가장 새 스톤이 되므로, 다음 미스는 다른 스톤을 재사용한다
 */
static bool
check_direct_write_onto_stone(void)
{
	BufFile    *f = temp_file_with_extra(2);
	char		blk[BLCKSZ];
	int64		reads;

	BufFileUseSteppingStones(f);
	memset(blk, 'a', BLCKSZ);
	for (int i = 0; i < 40; i++)
		BufFileWrite(f, blk, BLCKSZ);
	(void) read_in_block(f, 5);
	(void) read_in_block(f, 20);
	(void) read_in_block(f, 21);
	BufFileSeekBlock(f, 20);
	BufFileWrite(f, blk, BLCKSZ);

	/* 다른 곳의 점유가 풀의 불변식을 검사한다 */
	if (!BufFileHoldBlock(f, 5))
		return false;
	BufFileUnholdBlock(f, 5);
	(void) read_in_block(f, 19);
	reads = read_in_block(f, 20);
	reads += 2 * read_in_block(f, 21);
	BufFileClose(f);
	return reads == 2;
}

/*
 * 버퍼 하나로 제한된 파일에서 스톤 위를 걷는 걷기는 자신이 있는 블록만 두고,
 * 기본값인 버퍼 둘이면 그 앞 블록도 둔다
 */
static bool
check_walk_on_few_buffers(void)
{
	int64		reads[2];

	for (int two = 0; two < 2; two++)
	{
		BufFile    *f = temp_file_with_extra(1);
		char		blk[BLCKSZ];

		BufFileUseSteppingStones(f);
		if (!two)
			BufFileLimitBuffers(f, 1);
		memset(blk, 'a', BLCKSZ);
		for (int i = 0; i < 40; i++)
			BufFileWrite(f, blk, BLCKSZ);
		reads[two] = 0;
		for (int i = 0; i < 20; i++)
			reads[two] += read_in_block(f, i);
		reads[two] += read_in_block(f, 18);
		reads[two] += read_in_block(f, 19);
		BufFileClose(f);
	}
	return reads[0] == 22 && reads[1] == 20;
}

/*
 * 블록 열두 개, 블록 1, 5, 8에 쉬는 위치, 블록 11에 쓰기 위치, 여분 버퍼 둘.
 * 블록 1의 위치가 움직이기 시작한다: 캐시에서 버퍼 하나를 가져가고, 스톤 둘로
 * 블록 10까지 파일을 지나간 뒤, 블록 2로 점프해 돌아가 한 스텝 나아간다.
 */
static bool
check_walk_among_held_blocks(void)
{
	static const int rest[] = {1, 8, 11};
	static const int walk[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 2, 3};
	static const int cost[] = {0, 1, 1, 0, 0, 1, 1, 0, 1, 1, 1, 1};
	BufFile    *f = temp_file_with_extra(2);
	char		blk[BLCKSZ];
	bool		ok = true;

	BufFileUseSteppingStones(f);
	memset(blk, 'a', BLCKSZ);
	for (int i = 0; i < 12; i++)
		BufFileWrite(f, blk, BLCKSZ);

	/* 블록 7은 캐시에 있고, 거기서 가장 오래되었다 */
	(void) read_in_block(f, 7);
	for (int i = 0; i < lengthof(rest); i++)
	{
		(void) read_in_block(f, rest[i]);
		ok = BufFileHoldBlock(f, rest[i]) && ok;
	}

	/* 블록 4에서 온 위치가 블록 5에서 멈춘다 */
	BufFileStartWalk(f, -1);
	(void) read_in_block(f, 4);
	(void) read_in_block(f, 5);
	ok = BufFileRestBlock(f) == 5 && BufFileHoldBlock(f, 5) && ok;

	/* 블록 1의 위치가 이어받는다; 블록 7, 그다음 4가 자리를 내준다 */
	BufFileUnholdBlock(f, 1);
	BufFileSeekBlock(f, 1);
	BufFileStartWalk(f, 1);
	for (int i = 0; i < lengthof(walk); i++)
		ok = read_in_block(f, walk[i]) == cost[i] && ok;

	/* 점프가 블록 10을 캐시에 남겼다 */
	ok = read_in_block(f, 10) == 0 && read_in_block(f, 4) == 1 && ok;
	BufFileClose(f);
	return ok;
}

/*
 * buffile.c의 NOTES가 설명하는 대로의 풀 모델: 버퍼에 있는 블록, 그 점유와
 * 사용 순서, 그리고 걷기와 그 스톤들
 */
#define PM_MAXBUFS	64

typedef struct PoolModel
{
	int			nbufs;
	int			nheld;
	int			maxunheld;
	bool		use_stones;
	int64		blk[PM_MAXBUFS];
	int			holds[PM_MAXBUFS];
	bool		dirty[PM_MAXBUFS];
	uint64		lastuse[PM_MAXBUFS];
	uint64		usecount;
	int64		walkblk;
	int			nstones;
	int64		stones[2];
} PoolModel;

static int
pm_find(PoolModel *m, int64 blk)
{
	for (int i = 0; i < m->nbufs; i++)
	{
		if (m->blk[i] == blk)
			return i;
	}
	return -1;
}

static bool
pm_is_stone(PoolModel *m, int64 blk)
{
	return (m->nstones > 0 && m->stones[0] == blk) ||
		(m->nstones > 1 && m->stones[1] == blk);
}

static void
pm_drop_stone(PoolModel *m, int64 blk)
{
	if (m->nstones > 0 && m->stones[0] == blk)
		m->stones[0] = m->stones[1];
	else if (!(m->nstones > 1 && m->stones[1] == blk))
		return;
	m->nstones--;
}

/* 블록 'blk'가 스톤이면 가장 최근에 사용된 것으로 캐시에 남긴다 */
static void
pm_release_stone(PoolModel *m, int64 blk)
{
	if (pm_is_stone(m, blk))
	{
		pm_drop_stone(m, blk);
		m->lastuse[pm_find(m, blk)] = ++m->usecount;
	}
}

/* 블록 'blk'에서 읽거나 쓴다; 읽고 쓴 블록 수를 반환한다 */
static void
pm_access(PoolModel *m, int64 blk, bool write, int *nread, int *nwritten)
{
	int			i = pm_find(m, blk);
	int64		from = m->walkblk;

	*nread = *nwritten = 0;
	if (blk < from - 1 || blk > from + 1)
		pm_release_stone(m, from);
	if (i < 0)
	{
		if (m->nstones > 0 && m->stones[0] != from)
			i = pm_find(m, m->stones[0]);
		else if (m->nstones > 1)
			i = pm_find(m, m->stones[1]);
		else if (m->nbufs < m->nheld + m->maxunheld)
		{
			i = m->nbufs++;
			m->blk[i] = -1;
			m->dirty[i] = false;
			m->holds[i] = 0;
		}
		else
		{
			int			cache = -1;
			int			own = -1;

			/* 남은 스톤은 걷기가 선 블록뿐이다 */
			for (int j = 0; j < m->nbufs; j++)
			{
				if (m->holds[j] > 0)
					continue;
				if (pm_is_stone(m, m->blk[j]))
					own = j;
				else if (cache < 0 || m->lastuse[j] < m->lastuse[cache])
					cache = j;
			}
			i = cache >= 0 ? cache : own;
		}
		if (m->dirty[i])
			*nwritten = 1;
		pm_drop_stone(m, m->blk[i]);
		m->blk[i] = blk;
		m->dirty[i] = false;
		if (!write)
			*nread = 1;
		if (m->use_stones)
			m->stones[m->nstones++] = blk;
	}
	else if (blk != from && pm_is_stone(m, blk))
	{
		pm_drop_stone(m, blk);
		m->stones[m->nstones++] = blk;
	}
	m->walkblk = blk;
	m->lastuse[i] = ++m->usecount;
	if (write)
		m->dirty[i] = true;
}

static bool
pm_hold(PoolModel *m, int64 blk)
{
	int			i = pm_find(m, blk);

	if (i < 0)
		return false;
	if (m->holds[i]++ == 0)
		m->nheld++;
	pm_drop_stone(m, blk);
	return true;
}

static void
pm_unhold(PoolModel *m, int64 blk)
{
	int			i = pm_find(m, blk);

	if (--m->holds[i] == 0)
	{
		m->nheld--;
		m->lastuse[i] = ++m->usecount;
	}
}

static void
pm_start_walk(PoolModel *m, int64 blk, bool own)
{
	int			i = pm_find(m, blk);

	while (m->nstones > 0)
		pm_release_stone(m, m->stones[0]);
	m->walkblk = blk;
	if (own && m->use_stones && i >= 0 && m->holds[i] == 0)
		m->stones[m->nstones++] = blk;
}

/*
 * 블록 안의 무작위 읽기와 쓰기, 점유, 움직이는 위치의 교대는 모델과 같은
 * 블록을 읽고 쓰며, 풀을 모델의 크기로 남긴다
 */
static bool
pool_follows_model(uint64 seed, int extra, bool use_stones)
{
#define PM_BLOCKS	48
#define PM_HOLDS	8
	MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext,
											  "test_spill model",
											  ALLOCSET_DEFAULT_SIZES);
	MemoryContext oldcxt = MemoryContextSwitchTo(cxt);
	BufFile    *f = temp_file_with_extra(extra);
	PoolModel	m;
	pg_prng_state rng;
	char		blk[BLCKSZ];
	int64		held[PM_HOLDS];
	int			nheld = 0;
	int64		base;
	bool		ok = true;

	memset(&m, 0, sizeof(m));
	m.maxunheld = extra + 1;
	m.use_stones = use_stones;
	pg_prng_seed(&rng, seed);
	if (use_stones)
		BufFileUseSteppingStones(f);
	memset(blk, 'a', BLCKSZ);
	for (int i = 0; i < PM_BLOCKS; i++)
		BufFileWrite(f, blk, BLCKSZ);
	m.walkblk = PM_BLOCKS - 1;
	base = context_used(cxt);

	for (int op = 0; op < 3000 && ok; op++)
	{
		int			c = (int) pg_prng_uint64_range(&rng, 0, 99);
		int64		r0 = pgBufferUsage.temp_blks_read;
		int64		w0 = pgBufferUsage.temp_blks_written;
		int			nread = 0;
		int			nwritten = 0;

		if (c < 80)
		{
			/* 걷기 옆, 걷기가 있는 곳, 있었던 곳, 또는 아무 곳 */
			int			d = (int) pg_prng_uint64_range(&rng, 0, 9);
			int64		b = m.walkblk;
			bool		write = c < 20;

			if (d < 5)
				b += d < 3 ? 1 : -1;
			else if (d < 7 && m.nbufs > 0)
				b = m.blk[pg_prng_uint64_range(&rng, 0, m.nbufs - 1)];
			else if (d < 9)
				b = (int64) pg_prng_uint64_range(&rng, 0, PM_BLOCKS - 1);
			b = Min(Max(b, 0), PM_BLOCKS - 1);

			BufFileSeekBlock(f, b);
			if (write)
				BufFileWrite(f, blk, 100);
			else
				BufFileReadExact(f, blk, 100);
			pm_access(&m, b, write, &nread, &nwritten);
		}
		else if (c < 88 && nheld < PM_HOLDS)
		{
			int64		b = (int64) pg_prng_uint64_range(&rng, 0,
														 PM_BLOCKS - 1);
			bool		got;

			if (c < 84)
				b = BufFileRestBlock(f);
			got = BufFileHoldBlock(f, b);
			ok = got == pm_hold(&m, b);
			if (got)
				held[nheld++] = b;
		}
		else if (c < 94 && nheld > 0)
		{
			/* 점유를 내려놓고, 절반은 거기서부터 움직인다 */
			int			k = (int) pg_prng_uint64_range(&rng, 0, nheld - 1);
			int64		b = held[k];

			held[k] = held[--nheld];
			BufFileUnholdBlock(f, b);
			pm_unhold(&m, b);
			if (c < 91)
			{
				BufFileSeekBlock(f, b);
				BufFileStartWalk(f, b);
				pm_start_walk(&m, b, true);
			}
		}
		else
		{
			int64		b = (int64) pg_prng_uint64_range(&rng, 0,
														 PM_BLOCKS - 1);

			BufFileSeekBlock(f, b);
			BufFileStartWalk(f, -1);
			pm_start_walk(&m, b, false);
		}
		ok = ok && pgBufferUsage.temp_blks_read - r0 == nread &&
			pgBufferUsage.temp_blks_written - w0 == nwritten;
	}
	ok = ok && pool_buffers(cxt, base) == m.nbufs;
	BufFileClose(f);
	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(cxt);
	return ok;
}

static bool
check_pool_follows_model(void)
{
	static const int extras[] = {1, 2, 16};

	for (int e = 0; e < lengthof(extras); e++)
	{
		for (uint64 seed = 1; seed <= 4; seed++)
		{
			if (!pool_follows_model(seed, extras[e], false) ||
				!pool_follows_model(seed, extras[e], true))
				return false;
		}
	}
	return true;
}

/*
 * 블록 중간에서 시작해 두 블록씩 읽으면 사이의 온전한 블록은 파일에서
 * 곧바로 지나가고, 그래도 스톤 위를 걷는다
 */
static bool
check_wide_walk_spares_buffers(void)
{
	int64		reread[2];

	for (int stones = 0; stones < 2; stones++)
	{
		BufFile    *f = temp_file_with_extra(8);
		char	   *data = palloc0(2 * BLCKSZ);
		int64		pos;
		int64		before;

		if (stones)
			BufFileUseSteppingStones(f);
		for (int i = 0; i < 20; i++)
			BufFileWrite(f, data, 2 * BLCKSZ);
		for (int i = 0; i < 6; i++)
			(void) read_in_block(f, i * 2);
		pos = 20 * (int64) BLCKSZ + BLCKSZ / 2;
		for (int i = 0; i < 8; i++)
		{
			BufFileSeekPos(f, pos, SEEK_SET);
			BufFileReadExact(f, data, 2 * BLCKSZ);
			pos += 2 * BLCKSZ;
		}
		before = pgBufferUsage.temp_blks_read;
		for (int i = 0; i < 6; i++)
			(void) read_in_block(f, i * 2);
		reread[stones] = pgBufferUsage.temp_blks_read - before;
		BufFileClose(f);
		pfree(data);
	}
	return reread[0] == 6 && reread[1] == 0;
}

/*
 * 블록 크기 8kB마다 4000행을 담은 저장소를 여분 버퍼 'extra'개로 만들고,
 * 요청하면 스톤을 쓴다
 */
static void
tsb_fill_with_extra(TupstoreSpillBuf *b, int eflags, int nptrs, int extra, bool stones)
{
	int			nestlevel = NewGUCNestLevel();
	char		val[12];

	snprintf(val, sizeof(val), "%d", extra);
	(void) set_config_option("temp_file_extra_buffers", val, PGC_USERSET,
							 PGC_S_SESSION, GUC_ACTION_SAVE, true, 0, false);
	tsb_begin(b, eflags, nptrs, 100);
	if (stones)
		tuplestore_use_stepping_stones(b->ts);
	tsb_put(b, 4000 * Max(BLCKSZ / 8192, 1));
	AtEOXact_GUC(true, nestlevel);
}

/* 블록 'blk'의 가운데쯤에 있는 행 */
static int64
tsb_row_in_block(TupstoreSpillBuf *b, int64 blk)
{
	bool		used_disk;
	int64		size;

	tuplestore_get_stats(b->ts, &used_disk, &size);
	/* 색인을 뺀, 데이터 파일만 */
	size -= tsb_index_size(b);
	return (2 * blk + 1) * BLCKSZ * b->nextkey / (2 * size);
}

/*
 * WindowAgg처럼 tuplestore_use_stepping_stones()를 부르면, 블록 스무 개를 걷는
 * 포인터가 다른 포인터가 들른 블록들을 버퍼에 남겨 둔다
 */
static bool
check_store_walk_spares_blocks(void)
{
	int64		reread[3];
	bool		ok = true;

	/* 2: 저장소가 스필한 뒤에 스톤을 요청 */
	for (int stones = 0; stones < 3; stones++)
	{
		TupstoreSpillBuf b;

		tsb_fill_with_extra(&b, EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND, 2, 8,
							stones == 1);
		if (stones == 2)
			tuplestore_use_stepping_stones(b.ts);
		for (int blk = 2; blk <= 10; blk += 2)
		{
			tsb_seek(&b, 1, tsb_row_in_block(&b, blk));
			(void) tsb_read(&b, 1, true, 1);
		}
		tsb_seek(&b, 0, tsb_row_in_block(&b, 20));
		(void) tsb_read(&b, 0, true, tsb_row_in_block(&b, 40) -
						tsb_row_in_block(&b, 20));
		reread[stones] = 0;
		for (int blk = 2; blk < 10; blk += 2)
		{
			tsb_seek(&b, 1, tsb_row_in_block(&b, blk));
			reread[stones] += tsb_read_cost(&b, 1, true, 1);
		}
		ok = tsb_end(&b) && ok;
	}
	return ok && reread[0] == 4 && reread[1] == 0 && reread[2] == 0;
}

/*
 * Material처럼 스톤이 없으면 열 블록 전의 마크로 되돌아간 포인터가 그 블록을
 * 모두 버퍼에서 찾고, 스톤이 있으면 걷기가 끝난 블록 하나만 빼고 다시 읽는다
 */
static bool
check_store_restore_keeps_blocks(void)
{
	int64		reread[2];
	bool		ok = true;

	for (int stones = 0; stones < 2; stones++)
	{
		TupstoreSpillBuf b;
		int64		rows;

		tsb_fill_with_extra(&b, EXEC_FLAG_REWIND, 2, 16, stones);
		rows = tsb_row_in_block(&b, 30) - tsb_row_in_block(&b, 20);
		tsb_seek(&b, 0, tsb_row_in_block(&b, 20));
		tsb_copy(&b, 0, 1);
		(void) tsb_read(&b, 0, true, rows);
		tsb_copy(&b, 1, 0);
		reread[stones] = tsb_read_cost(&b, 0, true, rows);
		ok = tsb_end(&b) && ok;
	}
	return ok && reread[0] == 0 && reread[1] == 9;
}

/*
 * 혼자 읽는 포인터는 자신이 있는 블록과 마지막으로 떠난 블록을 버퍼에 두고,
 * 처음 시작한 블록은 두지 않는다
 */
static bool
check_lone_reader_leaves_blocks(void)
{
	TupstoreSpillBuf b;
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
 * 1 이상은 400행씩 떨어져 쉰다.  포인터 0은 파일 전체를 읽고, 'back'이면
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
	TupstoreSpillBuf b;
	int64		before;
	int64		empty;
	int64		used;
	void	   *arr;

	tsb_begin(&b, eflags, nptrs, 100);
	empty = context_used(cxt);
	(void) tsb_end(&b);
	MemoryContextReset(cxt);

	/* 빈 저장소의 튜플 배열로, 스필한 저장소는 이를 해제했다 */
	used = context_used(cxt);
	arr = palloc(Max(16384, ALLOCSET_SEPARATE_THRESHOLD + sizeof(void *)));
	empty -= context_used(cxt) - used;
	pfree(arr);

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
 * 저장소의 데이터 파일 풀은 자기만의 블록에 쉬는 위치(쓰기 쪽 포함)마다
 * 버퍼 하나, 움직이는 포인터를 위한 버퍼 하나, 그리고 하나 더를 가진다.
 * 역방향 스캔일 때만 쓰는 색인 파일은 같은 규칙을 따르는 자기만의 풀을
 * 가지며, 그 풀은 파일의 블록 수보다 많은 버퍼를 가질 수 없다.  어느 풀도
 * 포인터가 파일을 훑고 지나가도, 그 뒤에 거꾸로 읽고 seek을 해도 커지지
 * 않는다.
 */
static bool
check_store_pool_follows_pointers(void)
{
	for (int back = 0; back < 2; back++)
	{
		/* 역방향 스캔이면 2000행 각각과 끝에 대한 색인 항목 */
		int64		idxblocks = back ?
			(2001 * (int64) sizeof(int64) + BLCKSZ - 1) / BLCKSZ : 0;
		int64		grown1;
		int64		grown5;
		int64		one = store_memory(1, back != 0, &grown1);
		int64		five = store_memory(5, back != 0, &grown5);

		if (one < 0 || five < 0 || grown1 >= BLCKSZ || grown5 >= BLCKSZ)
			return false;

		if (one / BLCKSZ != 3 + Min(idxblocks, 3) ||
			five / BLCKSZ != 7 + Min(idxblocks, 7))
			return false;
	}
	return true;
}

/*
 * 자기 포인터를 하나씩 받는 짧은 스캔 쉰 개가 각자 자기만의 블록에서 멈추고
 * 포인터를 해제한다.  모든 스캔이 슬롯 1을 재사용하며, 풀은 스캔들이 멈춘
 * 블록만큼 커지지 않는다.
 */
static bool
check_freed_pointers_drop_holds(void)
{
	MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext,
											  "test_spill free",
											  ALLOCSET_DEFAULT_SIZES);
	MemoryContext oldcxt = MemoryContextSwitchTo(cxt);
	TupstoreSpillBuf b;
	int64		before;
	bool		ok = true;

	tsb_begin(&b, EXEC_FLAG_REWIND, 1, 100);
	tsb_put(&b, 4000);
	(void) tsb_read(&b, 0, true, 1);
	before = context_used(cxt);

	/* 100바이트 행, 블록마다 약 70개: 스캔 i는 블록 i에서 멈춘다 */
	for (int i = 0; i < 50 && ok; i++)
	{
		int			ptr = tuplestore_alloc_read_pointer(b.ts, EXEC_FLAG_REWIND);

		ok = ptr == 1;
		tuplestore_select_read_pointer(b.ts, ptr);
		tuplestore_rescan(b.ts);
		for (int64 k = 0; k <= (int64) i * 70 && ok; k++)
		{
			bool		isnull;

			ok = tuplestore_gettupleslot(b.ts, true, false, b.slot) &&
				DatumGetInt64(slot_getattr(b.slot, 1, &isnull)) == k &&
				!isnull;
		}
		tuplestore_free_read_pointer(b.ts, ptr);
	}
	/* 역방향 스캔이 없으면 데이터 파일 하나뿐이며, 그 풀은 찰 수 있다 */
	ok = ok && context_used(cxt) - before < 3 * BLCKSZ;
	ok = tsb_end(&b) && ok;
	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(cxt);
	return ok;
}

/*
 * 쉬는 동안 해제한 포인터와 활성 상태에서 해제한 포인터는 행이 추가되고,
 * 저장소가 비워지고 다시 스필해도 해제된 채로 남는다; 그 뒤 할당은 해제된 가장
 * 낮은 슬롯부터 재사용하고, 재사용된 포인터는 포인터 0의 복사본으로서 처음부터
 * 읽는다.  해제된 포인터가 되살아나는 것은 tuplestore.c의 어서션(assertion)만
 * 잡아낸다.
 */
static bool
check_freed_pointers_stay_freed(void)
{
	TupstoreSpillBuf b;
	bool		ok;
	bool		isnull;
	int			p1;
	int			p2;
	int			p3;

	tsb_begin(&b, EXEC_FLAG_REWIND, 3, 100);
	tsb_put(&b, 4000);
	(void) tsb_read(&b, 1, true, 2000);
	(void) tsb_read(&b, 2, true, 1000);
	tuplestore_free_read_pointer(b.ts, 1);
	tuplestore_free_read_pointer(b.ts, 2);
	b.active = 0;
	tsb_put(&b, 1000);
	tuplestore_clear(b.ts);
	b.nextkey = 0;
	b.pos[0] = 0;
	b.eof[0] = false;
	tsb_put(&b, 4000);

	p1 = tuplestore_alloc_read_pointer(b.ts, EXEC_FLAG_REWIND);
	p2 = tuplestore_alloc_read_pointer(b.ts, EXEC_FLAG_REWIND);
	p3 = tuplestore_alloc_read_pointer(b.ts, EXEC_FLAG_REWIND);
	ok = p1 == 1 && p2 == 2 && p3 == 3;

	tuplestore_select_read_pointer(b.ts, p2);
	for (int64 k = 0; k < 100 && ok; k++)
		ok = tuplestore_gettupleslot(b.ts, true, false, b.slot) &&
			DatumGetInt64(slot_getattr(b.slot, 1, &isnull)) == k && !isnull;
	ok = ok && tsb_read(&b, 0, true, 4000) == 4000;
	return tsb_end(&b) && ok;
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
 * 그리고 연속 블록이 늘리는, 일부만 채워진 더티 상태의 마지막 블록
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
		ErrorData  *edata;

		MemoryContextSwitchTo(oldcxt);
		edata = CopyErrorData();
		FlushErrorState();
		RollbackAndReleaseCurrentSubTransaction();
		/* 여기서 기다리는 실패만 예상된 것이다 */
		if (edata->sqlerrcode != ERRCODE_CONFIGURATION_LIMIT_EXCEEDED)
			ReThrowError(edata);
		FreeErrorData(edata);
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

/*
 * 행을 가져오지 않고 읽기 포인터를 차례로 활성화하면 아무것도 읽고 쓰지
 * 않으며, 그 뒤 각자 다음 행을 버퍼에서 찾는다
 */
static bool
check_pointer_switch_is_free(void)
{
	TupstoreSpillBuf b;
	int64		r0;
	int64		w0;
	int64		reads = 0;
	bool		ok;

	tsb_begin(&b, EXEC_FLAG_REWIND, 4, 100);
	tsb_put(&b, 4000);
	for (int p = 3; p >= 0; p--)
		(void) tsb_read(&b, p, true, 900 * p + 5);
	r0 = pgBufferUsage.temp_blks_read;
	w0 = pgBufferUsage.temp_blks_written;
	for (int i = 0; i < 40; i++)
	{
		tuplestore_select_read_pointer(b.ts, (i * 3 + 1) % 4);
		b.active = (i * 3 + 1) % 4;
	}
	ok = pgBufferUsage.temp_blks_read == r0 &&
		pgBufferUsage.temp_blks_written == w0;
	for (int p = 0; p < 4; p++)
		reads += tsb_read_cost(&b, p, true, 1);
	return tsb_end(&b) && ok && reads == 0;
}

/*
 * 블록 경계를 넘어가 멈춘 포인터는, 다른 포인터가 다른 곳을 읽은 뒤 되돌아갈
 * 때 떠난 블록을 아직 버퍼에서 찾는다
 */
static bool
check_resting_pointer_keeps_neighbor(void)
{
	TupstoreSpillBuf b;
	int64		per;
	int64		back;

	tsb_fill_with_extra(&b, EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND, 2, 2, true);
	per = tsb_row_in_block(&b, 21) - tsb_row_in_block(&b, 20);
	tsb_seek(&b, 0, tsb_row_in_block(&b, 20));
	(void) tsb_read(&b, 0, true, per);
	tsb_seek(&b, 1, tsb_row_in_block(&b, 5));
	(void) tsb_read(&b, 1, true, 1);
	back = tsb_read_cost(&b, 0, false, per);
	return tsb_end(&b) && back == 0;
}

/*
 * 블록 열두 개에 흩어진 행을 가져오면, 점프가 떠난 블록을 캐시에 남기므로
 * 여분 버퍼 열여섯 개로는 블록마다 대략 한 번 읽는다.  여분 버퍼가 하나이면
 * 가져오기 대부분이 블록을 읽는다.
 */
static bool
check_scattered_fetches_use_cache(void)
{
	int64		reads[2];
	bool		ok = true;

	for (int c = 0; c < 2; c++)
	{
		TupstoreSpillBuf b;
		uint32		r = 1;
		int64		before;

		tsb_fill_with_extra(&b, EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND, 2,
							c == 0 ? 16 : 1, true);
		(void) tsb_read(&b, 1, true, 10);
		before = pgBufferUsage.temp_blks_read;
		for (int i = 0; i < 500; i++)
		{
			r = r * 1103515245 + 12345;
			tsb_seek(&b, 0, tsb_row_in_block(&b, 10 + (r >> 8) % 12));
			(void) tsb_read(&b, 0, true, 1);
		}
		reads[c] = pgBufferUsage.temp_blks_read - before;
		ok = tsb_end(&b) && ok;
	}
	return ok && reads[0] <= 24 && reads[1] >= 200;
}

/*
 * 스톤 위를 걷는 저장소를 혼자 읽는 포인터가 훑고 지나가도, 여분 버퍼가 얼마든
 * 풀은 위치들이 쓰는 버퍼에 머문다; 가장 오래전에 사용된 버퍼 규칙에서는 그
 * 훑기가 풀을 채운다
 */
static bool
check_pass_keeps_pool_small(void)
{
	int64		used[2];
	bool		ok = true;

	for (int stones = 0; stones < 2; stones++)
	{
		MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext,
												  "test_spill pass",
												  ALLOCSET_DEFAULT_SIZES);
		MemoryContext oldcxt = MemoryContextSwitchTo(cxt);
		TupstoreSpillBuf b;

		tsb_fill_with_extra(&b, EXEC_FLAG_REWIND, 1, 16, stones != 0);
		(void) tsb_read(&b, 0, true, 4000);
		used[stones] = context_used(cxt);
		ok = tsb_end(&b) && ok;
		MemoryContextSwitchTo(oldcxt);
		MemoryContextDelete(cxt);
	}
	return ok && used[0] - used[1] >= 10 * BLCKSZ;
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
	put_check(rsinfo, "walk_spares_buffers", check_walk_spares_buffers());
	put_check(rsinfo, "walk_passes_borrowed_block",
			  check_walk_passes_borrowed_block());
	put_check(rsinfo, "backward_walk_spares_buffers",
			  check_backward_walk_spares_buffers());
	put_check(rsinfo, "walk_steps_back", check_walk_steps_back());
	put_check(rsinfo, "jump_takes_remaining_stone",
			  check_jump_takes_remaining_stone());
	put_check(rsinfo, "jump_hit_is_borrowed", check_jump_hit_is_borrowed());
	put_check(rsinfo, "new_walk_starts_own", check_new_walk_starts_own());
	put_check(rsinfo, "new_walk_spares_stones",
			  check_new_walk_spares_stones());
	put_check(rsinfo, "direct_blocks_move_walk",
			  check_direct_blocks_move_walk());
	put_check(rsinfo, "walk_on_few_buffers", check_walk_on_few_buffers());
	put_check(rsinfo, "walk_among_held_blocks",
			  check_walk_among_held_blocks());
	put_check(rsinfo, "direct_write_onto_stone",
			  check_direct_write_onto_stone());
	put_check(rsinfo, "pool_follows_model", check_pool_follows_model());
	put_check(rsinfo, "wide_walk_spares_buffers",
			  check_wide_walk_spares_buffers());
	put_check(rsinfo, "store_walk_spares_blocks",
			  check_store_walk_spares_blocks());
	put_check(rsinfo, "store_restore_keeps_blocks",
			  check_store_restore_keeps_blocks());
	put_check(rsinfo, "store_pool_follows_pointers",
			  check_store_pool_follows_pointers());
	put_check(rsinfo, "freed_pointers_drop_holds",
			  check_freed_pointers_drop_holds());
	put_check(rsinfo, "freed_pointers_stay_freed",
			  check_freed_pointers_stay_freed());
	put_check(rsinfo, "pointer_switch_is_free",
			  check_pointer_switch_is_free());
	put_check(rsinfo, "resting_pointer_keeps_neighbor",
			  check_resting_pointer_keeps_neighbor());
	put_check(rsinfo, "scattered_fetches_use_cache",
			  check_scattered_fetches_use_cache());
	put_check(rsinfo, "pass_keeps_pool_small",
			  check_pass_keeps_pool_small());
	put_check(rsinfo, "write_over_buffered_block",
			  check_write_over_buffered_block());
	put_check(rsinfo, "unaligned_write_over_buffer",
			  check_unaligned_write_over_buffer());
	put_check(rsinfo, "failed_write_over_buffer",
			  check_failed_write_over_buffer());
	AtEOXact_GUC(true, save_nestlevel);
	return (Datum) 0;
}
