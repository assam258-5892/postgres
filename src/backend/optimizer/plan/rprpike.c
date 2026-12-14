/*-------------------------------------------------------------------------
 *
 * rprpike.c
 *	  Compile a row pattern element array into a Pike VM program.
 *
 * Used when debug_rpr_engine = pike (prototype).  Every quantifier copy is
 * unrolled, so a thread is just a program counter parked on a VAR.
 * Nullable groups carry the NFA engine's empty-iteration guard as MARK/END
 * instructions.  The executor side is execRPRPike.c.
 *
 * The encoding is described with RPRPikeOp in plannodes.h.  Every item ends
 * by falling through to the next one (an alternation branch jumps over the
 * later branches), so an item's size depends only on the item itself.  Jump
 * operands are relative, so equal copies are equal words, and the program is
 * stored as blocks and index arrays that are each stored once.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/backend/optimizer/plan/rprpike.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "miscadmin.h"
#include "optimizer/rpr.h"
#include "utils/hsearch.h"
#include "utils/memutils.h"

int			debug_rpr_pike_max_blocks = 16777216;

#define PIKE_MAX_LEVELS		6	/* 64^6 blocks cover any int32 pc */
#define PIKE_RUN_MAX_COPY	65536	/* longest copy replayed by phase */

typedef struct PikeBlockEnt
{
	uint32		key[RPR_PIKE_BLOCK];
	int32		id;
} PikeBlockEnt;

typedef struct PikeArrayEnt
{
	int32		key[RPR_PIKE_BLOCK];
	int32		id;
} PikeArrayEnt;

typedef struct RPRPikeCompiler
{
	RPRPatternElement *el;

	/* per item, indexed by its first element; sizeOf -1 = not computed */
	int64	   *sizeOf;			/* words */
	int64	   *varsOf;			/* VAR words */
	int64	   *domOf;			/* VARs classed by an enclosing frame */
	int16	   *loopOfEnd;		/* END elem idx -> loopId, -1 */
	int32		numLoops;

	/* output stream */
	int64		pc;
	uint32		cur[RPR_PIKE_BLOCK];
	int			curN;
	int32		pend[PIKE_MAX_LEVELS + 1][RPR_PIKE_BLOCK];
	int			pendN[PIKE_MAX_LEVELS + 1];
	uint32	   *blocks;
	int32		nBlocks;
	int32		capBlocks;
	int32	   *arrays;
	int32		nArrays;
	int32		capArrays;
	HTAB	   *blockHash;
	HTAB	   *arrayHash;

	/* capture of one copy for a run */
	bool		capturing;
	bool		capWide;		/* the capture needed an operand word */
	uint32	   *capBuf;
	int64		capN;
	int64		capCap;

	/* dominance: VARs of the current frame copy get domBase + domJ++ */
	bool		domOn;
	int32		domBase;
	int32		domJ;
	int32		numClasses;
} RPRPikeCompiler;

static int64 pike_seq_size(RPRPikeCompiler *c, int lo, int hi);
static int64 pike_seq_vars(RPRPikeCompiler *c, int lo, int hi);
static int64 pike_seq_dom(RPRPikeCompiler *c, int lo, int hi);
static void pike_emit_seq(RPRPikeCompiler *c, int lo, int hi);

/***********************************************************************
 * Block and array store
 ***********************************************************************/

static int32
pike_intern_block(RPRPikeCompiler *c, const uint32 *words)
{
	PikeBlockEnt *ent;
	bool		found;

	ent = hash_search(c->blockHash, words, HASH_ENTER, &found);
	if (found)
		return ent->id;

	if (c->nBlocks >= debug_rpr_pike_max_blocks)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("row pattern program needs more than %d blocks",
						debug_rpr_pike_max_blocks),
				 errhint("Raise \"debug_rpr_pike_max_blocks\".")));
	if (c->nBlocks == c->capBlocks)
	{
		c->capBlocks *= 2;
		c->blocks = repalloc_huge(c->blocks, (Size) c->capBlocks *
								  RPR_PIKE_BLOCK * sizeof(uint32));
	}
	memcpy(&c->blocks[(Size) c->nBlocks * RPR_PIKE_BLOCK], words,
		   RPR_PIKE_BLOCK * sizeof(uint32));
	ent->id = c->nBlocks++;
	return ent->id;
}

static int32
pike_intern_array(RPRPikeCompiler *c, const int32 *entries)
{
	PikeArrayEnt *ent;
	bool		found;

	ent = hash_search(c->arrayHash, entries, HASH_ENTER, &found);
	if (found)
		return ent->id;

	if (c->nArrays == c->capArrays)
	{
		c->capArrays *= 2;
		c->arrays = repalloc_huge(c->arrays, (Size) c->capArrays *
								  RPR_PIKE_BLOCK * sizeof(int32));
	}
	memcpy(&c->arrays[(Size) c->nArrays * RPR_PIKE_BLOCK], entries,
		   RPR_PIKE_BLOCK * sizeof(int32));
	ent->id = c->nArrays++;
	return ent->id;
}

/* Append an index at level l; a full array moves up one level */
static void
pike_push_entry(RPRPikeCompiler *c, int l, int32 idx)
{
	Assert(l <= PIKE_MAX_LEVELS);
	c->pend[l][c->pendN[l]++] = idx;
	if (c->pendN[l] == RPR_PIKE_BLOCK && l < PIKE_MAX_LEVELS)
	{
		c->pendN[l] = 0;
		pike_push_entry(c, l + 1, pike_intern_array(c, c->pend[l]));
	}
}

/* Append one word to the program, or to the capture buffer */
static inline void
pike_word(RPRPikeCompiler *c, uint32 w)
{
	if (c->capturing)
	{
		if (c->capN == c->capCap)
		{
			c->capCap *= 2;
			c->capBuf = repalloc_huge(c->capBuf, c->capCap * sizeof(uint32));
		}
		c->capBuf[c->capN++] = w;
		return;
	}
	c->cur[c->curN++] = w;
	c->pc++;
	if (c->curN == RPR_PIKE_BLOCK)
	{
		c->curN = 0;
		pike_push_entry(c, 0, pike_intern_block(c, c->cur));
	}
}

/***********************************************************************
 * Instruction words
 ***********************************************************************/

#define FITS(v, bits)	((v) >= -((int64) 1 << ((bits) - 1)) && \
						 (v) < ((int64) 1 << ((bits) - 1)))

#define PIKE_SPLIT_BITS		14
#define PIKE_JMP_BITS		28
#define PIKE_END_BITS		10
#define PIKE_LOOP_BITS		3

/* Operand words an operand needs: none when its field holds it */
static inline int
pike_seg(int64 v, int bits)
{
	return FITS(v, bits) ? 0 : 1;
}

static inline int
pike_split_len(int64 x, int64 y)
{
	return 1 + pike_seg(x, PIKE_SPLIT_BITS) + pike_seg(y, PIKE_SPLIT_BITS);
}

static inline int
pike_jmp_len(int64 x)
{
	return 1 + pike_seg(x, PIKE_JMP_BITS);
}

static inline int
pike_end_len(int16 loop, int64 x, int64 y)
{
	return 1 + (loop >= RPR_PIKE_W_LOOP_X ? 1 : 0) +
		pike_seg(x, PIKE_END_BITS) + pike_seg(y, PIKE_END_BITS);
}

/*
 * Field bits for operand v, taken from the end of the instruction.  One too
 * wide goes to the operand word ext[*next], which sits that many words after
 * the word after the instruction word; the field locates it, and the word
 * holds the target taken from its own place.  The caller fixes the words
 * after the instruction word first, so (*next) is final for this operand.
 */
static uint32
pike_field(RPRPikeCompiler *c, int64 v, int bits, int len, uint32 *ext,
		   int *next, bool *wide)
{
	int64		w;

	*wide = !FITS(v, bits);
	if (!*wide)
		return (uint32) (v & (((int64) 1 << bits) - 1));
	if (c->capturing)
	{
		/* a replayed copy has no fixed place; pike_emit_run gives it up */
		c->capWide = true;
		ext[*next] = 0;
	}
	else
	{
		/* the target itself; c->pc is where the instruction word goes */
		w = c->pc + len + v;
		Assert(w >= 0 && w <= PG_INT32_MAX);
		ext[*next] = (uint32) w;
	}
	return (uint32) (*next)++;
}

/* The instruction word, then its operand words */
static void
pike_emit_ext(RPRPikeCompiler *c, uint32 w, const uint32 *ext, int next)
{
	pike_word(c, w);
	for (int i = 0; i < next; i++)
		pike_word(c, ext[i]);
}

static void
pike_emit_var(RPRPikeCompiler *c, RPRVarId varId)
{
	uint32		cls = RPR_PIKE_NOCLASS;

	if (c->domOn)
		cls = (uint32) (c->domBase + c->domJ++);
	pike_word(c, RPR_PIKE_W_VAR | ((uint32) varId << 4) | (cls << 16));
}

/* SPLIT preferring "more" when greedy and "less" when reluctant */
static void
pike_emit_split(RPRPikeCompiler *c, bool reluctant, int64 more, int64 less)
{
	int64		x = reluctant ? less : more;
	int64		y = reluctant ? more : less;
	uint32		ext[2];
	int			next = 0;
	bool		wx,
				wy;
	int			len = pike_split_len(x, y);
	uint32		lx = pike_field(c, x, PIKE_SPLIT_BITS, len, ext, &next, &wx);
	uint32		ly = pike_field(c, y, PIKE_SPLIT_BITS, len, ext, &next, &wy);
	uint32		code = RPR_PIKE_W_SPLIT + (wx ? 1 : 0) + (wy ? 2 : 0);

	pike_emit_ext(c, code | (lx << 4) | (ly << 18), ext, next);
}

static void
pike_emit_jmp(RPRPikeCompiler *c, int64 x)
{
	uint32		ext[1];
	int			next = 0;
	bool		wx;
	uint32		lx = pike_field(c, x, PIKE_JMP_BITS, pike_jmp_len(x), ext,
								&next, &wx);

	pike_emit_ext(c, (wx ? RPR_PIKE_W_JMP_X : RPR_PIKE_W_JMP) | (lx << 4),
				  ext, next);
}

static void
pike_emit_end(RPRPikeCompiler *c, uint8 flags, int16 loop, int64 x, int64 y)
{
	uint32		ext[3];
	int			next = 0;
	bool		wx,
				wy;
	int			len = pike_end_len(loop, x, y);
	uint32		ll = (uint32) loop;
	uint32		lx,
				ly,
				code;

	/* the loop id word comes first, at the word after the instruction */
	if (loop >= RPR_PIKE_W_LOOP_X)
	{
		ext[next++] = (uint32) loop;
		ll = RPR_PIKE_W_LOOP_X;
	}
	lx = pike_field(c, x, PIKE_END_BITS, len, ext, &next, &wx);
	ly = pike_field(c, y, PIKE_END_BITS, len, ext, &next, &wy);
	code = RPR_PIKE_W_END + (wx ? 1 : 0) + (wy ? 2 : 0);
	pike_emit_ext(c, code | ((uint32) flags << 4) | (ll << 9) |
				  (lx << 12) | (ly << 22), ext, next);
}

/***********************************************************************
 * Runs of equal copies
 ***********************************************************************/

typedef void (*PikeCopyFn) (RPRPikeCompiler *c, void *arg);

/*
 * pike_emit_run
 *		Emit n equal copies of len words.  One copy is captured; from the
 *		first block boundary on, a block starting at a given phase within
 *		the copy always holds the same words, so its index is looked up by
 *		phase instead of being built and hashed again.
 */
static void
pike_emit_run(RPRPikeCompiler *c, PikeCopyFn fn, void *arg, int64 n, int64 len)
{
	int64		total = n * len;
	int64		idx = 0;
	uint32	   *buf;
	int32	   *phaseId;
	uint32		tmp[RPR_PIKE_BLOCK];
	int32		saveJ;

	if (c->capturing || n < 3 || len == 0 || len > PIKE_RUN_MAX_COPY)
	{
		for (int64 i = 0; i < n; i++)
		{
			CHECK_FOR_INTERRUPTS();
			fn(c, arg);
		}
		return;
	}

	saveJ = c->domJ;
	c->capturing = true;
	c->capWide = false;
	c->capN = 0;
	fn(c, arg);
	c->capturing = false;
	Assert(c->capN == len);

	/* an operand word holds a target pc, so emit each copy in place */
	if (c->capWide)
	{
		c->domJ = saveJ;
		for (int64 i = 0; i < n; i++)
		{
			CHECK_FOR_INTERRUPTS();
			fn(c, arg);
		}
		return;
	}
	buf = palloc(sizeof(uint32) * len);
	memcpy(buf, c->capBuf, sizeof(uint32) * len);

	while (idx < total && c->curN != 0)
		pike_word(c, buf[idx++ % len]);

	phaseId = palloc(sizeof(int32) * len);
	memset(phaseId, -1, sizeof(int32) * len);
	for (uint32 iter = 0; total - idx >= RPR_PIKE_BLOCK; iter++)
	{
		int64		ph = idx % len;
		int32		id = phaseId[ph];

		if ((iter & 0xFFFF) == 0)
			CHECK_FOR_INTERRUPTS();
		if (id < 0)
		{
			for (int i = 0; i < RPR_PIKE_BLOCK; i++)
				tmp[i] = buf[(ph + i) % len];
			id = phaseId[ph] = pike_intern_block(c, tmp);
		}
		pike_push_entry(c, 0, id);
		c->pc += RPR_PIKE_BLOCK;
		idx += RPR_PIKE_BLOCK;
	}
	while (idx < total)
		pike_word(c, buf[idx++ % len]);

	pfree(phaseId);
	pfree(buf);
}

/***********************************************************************
 * Items: sizes
 ***********************************************************************/

static void
pike_check_size(int64 size)
{
	if (size >= PG_INT32_MAX)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("row pattern is too complex"),
				 errdetail("The unrolled program would exceed %d words.",
						   PG_INT32_MAX - 1)));
}

/* Item end: a VAR, BEGIN..END, or ALT..last SEP */
static int
pike_item_end(RPRPatternElement *elements, int i)
{
	RPRPatternElement *elem = &elements[i];

	if (RPRElemIsVar(elem))
		return i;
	if (RPRElemIsBegin(elem))
		return elem->jump;
	if (RPRElemIsAlt(elem))
	{
		int			sep = elem->jump;

		while (elements[sep].jump != RPR_ELEMIDX_INVALID)
			sep = elements[sep].jump;
		return sep;
	}
	elog(ERROR, "unexpected row pattern element %d at position %d",
		 elem->varId, i);
	return i;					/* keep compiler quiet */
}

/* Copies of VAR{min,max} or (...){min,max}; 0 when max is 0 */
static int64
pike_copies(RPRPatternElement *q)
{
	return RPRElemIsUnbounded(q) ? Max(q->min, 1) : q->max;
}

/* Does BEGIN b .. END e contain a group that can loop on an empty body? */
static bool
pike_body_has_nullable(RPRPikeCompiler *c, int b, int e)
{
	for (int i = b + 1; i < e; i++)
	{
		RPRPatternElement *elem = &c->el[i];

		if (RPRElemIsEnd(elem) && RPRElemCanEmptyLoop(elem))
			return true;
	}
	return false;
}

static bool
pike_var_is_frame(RPRPatternElement *q)
{
	return RPRElemIsUnbounded(q) && q->min >= 2;
}

static bool
pike_group_is_frame(RPRPikeCompiler *c, int b, int e)
{
	RPRPatternElement *end = &c->el[e];

	return !RPRElemCanEmptyLoop(end) && RPRElemIsUnbounded(end) &&
		end->min >= 2 && !pike_body_has_nullable(c, b, e);
}

/* Does [lo, hi) hold a dominance frame? */
static bool
pike_seq_has_frame(RPRPikeCompiler *c, int lo, int hi)
{
	for (int i = lo; i < hi; i++)
	{
		RPRPatternElement *elem = &c->el[i];

		if (RPRElemIsVar(elem) && pike_var_is_frame(elem))
			return true;
		if (RPRElemIsBegin(elem) && pike_group_is_frame(c, i, elem->jump))
			return true;
	}
	return false;
}

/*
 * Total size of n copies that each end in an exit to the item end, going
 * back from the last of them; dist is the distance already behind them.
 * Each copy is base words plus a short or long instruction by its distance;
 * once the distance no longer fits, it stays so.
 */
static int64
pike_exit_copies_size(int64 n, int64 base, int64 dist, int shortLen,
					  int longLen, int bits)
{
	int64		total = 0;

	while (n > 0 && FITS(dist, bits))
	{
		int64		s = base + shortLen;

		total += s;
		dist += s;
		n--;
	}
	return total + n * (base + longLen);
}

static int64
pike_var_size(RPRPatternElement *q)
{
	bool		inf = RPRElemIsUnbounded(q);
	int64		m = pike_copies(q);
	int64		size;
	int64		last;

	if (q->min == 1 && q->max == 1)
		return 1;
	if (m == 0)
		return 0;

	/* copy m loops to itself, or falls out at max */
	last = inf ? 2 : 1;
	/* copies [max(min,1), m-1] end in SPLIT(next, end) */
	size = last + pike_exit_copies_size(Max(m - Max(q->min, 1), 0), 1, last,
										1, 2, PIKE_SPLIT_BITS);
	/* copies below min are a bare VAR */
	if (q->min > 1)
		size += q->min - 1;
	if (q->min == 0)
		size += pike_split_len(0, size);
	return size;
}

static int64
pike_group_size(RPRPikeCompiler *c, int b, int e)
{
	RPRPatternElement *end = &c->el[e];
	bool		inf = RPRElemIsUnbounded(end);
	int64		m = pike_copies(end);
	int64		body = pike_seq_size(c, b + 1, e);
	int64		size;
	int64		last;

	if (m == 0)
		return 0;

	if (RPRElemCanEmptyLoop(end))
	{
		int16		loop;
		int			len0;

		/* MARK, then per copy: body, END(next or self, item end) */
		if (c->loopOfEnd[e] < 0)
			c->loopOfEnd[e] = c->numLoops++;
		loop = c->loopOfEnd[e];
		len0 = pike_end_len(loop, 0, 0);
		last = body + len0;
		if (inf)
			last += pike_seg(-(body + len0), PIKE_END_BITS);
		size = 1 + last + pike_exit_copies_size(m - 1, body, last, len0,
												len0 + 1, PIKE_END_BITS);
	}
	else
	{
		/* copy m: SPLIT(self, end) when it can loop */
		last = body;
		if (inf)
			last += pike_split_len(-(body + 1), 0);
		size = last + pike_exit_copies_size(Max(m - Max(end->min, 1), 0),
											body, last, 1, 2, PIKE_SPLIT_BITS);
		if (end->min > 1)
			size += (end->min - 1) * body;
	}
	if (end->min == 0)
		size += pike_split_len(0, size);
	return size;
}

/* An alternation: SPLITs, then each branch with a JMP over the later ones */
typedef struct PikeAltLayout
{
	int			nb;
	int		   *start;			/* first element of branch j */
	int		   *stop;			/* its SEP */
	int64	   *bsize;
	int		   *jlen;			/* JMP after branch j, 0 for the last */
	int		   *slen;			/* SPLIT j, 0 for j = nb - 1 */
	int64		size;
} PikeAltLayout;

/* Operands of SPLIT j, relative to the pc after it */
static void
pike_alt_split_ops(PikeAltLayout *L, int j, int64 *x, int64 *y)
{
	int64		toBranch = 0;

	for (int k = j + 1; k < L->nb - 1; k++)
		toBranch += L->slen[k];
	for (int k = 0; k < j; k++)
		toBranch += L->bsize[k] + L->jlen[k];
	*x = toBranch;
	if (j < L->nb - 2)
		*y = 0;
	else
		*y = toBranch + L->bsize[j] + L->jlen[j];
}

static void
pike_alt_layout(RPRPikeCompiler *c, int a, PikeAltLayout *L)
{
	int			nb = 0;
	int			sep;
	int			start;
	int64		dist;
	bool		changed;

	for (sep = c->el[a].jump; sep != RPR_ELEMIDX_INVALID; sep = c->el[sep].jump)
		nb++;
	Assert(nb >= 1);
	L->nb = nb;
	L->start = palloc(sizeof(int) * nb);
	L->stop = palloc(sizeof(int) * nb);
	L->bsize = palloc(sizeof(int64) * nb);
	L->jlen = palloc(sizeof(int) * nb);
	L->slen = palloc(sizeof(int) * nb);

	start = c->el[a].next;
	sep = c->el[a].jump;
	for (int j = 0; j < nb; j++)
	{
		L->start[j] = start;
		L->stop[j] = sep;
		L->bsize[j] = pike_seq_size(c, start, sep);
		start = sep + 1;
		sep = c->el[sep].jump;
	}

	/* JMPs, back to front */
	dist = 0;
	for (int j = nb - 1; j >= 0; j--)
	{
		L->jlen[j] = (j < nb - 1) ? pike_jmp_len(dist) : 0;
		dist += L->jlen[j] + L->bsize[j];
	}

	/* SPLITs start short and grow until every operand fits */
	for (int j = 0; j < nb; j++)
		L->slen[j] = (j < nb - 1) ? 1 : 0;
	do
	{
		changed = false;
		for (int j = 0; j < nb - 1; j++)
		{
			int64		x;
			int64		y;

			pike_alt_split_ops(L, j, &x, &y);
			if (pike_split_len(x, y) > L->slen[j])
			{
				L->slen[j] = pike_split_len(x, y);
				changed = true;
			}
		}
	} while (changed);

	L->size = 0;
	for (int j = 0; j < nb; j++)
		L->size += L->slen[j] + L->bsize[j] + L->jlen[j];
}

static void
pike_alt_free(PikeAltLayout *L)
{
	pfree(L->start);
	pfree(L->stop);
	pfree(L->bsize);
	pfree(L->jlen);
	pfree(L->slen);
}

static void
pike_item_measure(RPRPikeCompiler *c, int i)
{
	RPRPatternElement *elem = &c->el[i];
	int64		size;
	int64		vars;
	int64		dom;

	if (c->sizeOf[i] >= 0)
		return;

	check_stack_depth();

	if (RPRElemIsVar(elem))
	{
		size = pike_var_size(elem);
		vars = (elem->min == 1 && elem->max == 1) ? 1 : pike_copies(elem);
		dom = pike_var_is_frame(elem) ? 0 : vars;
	}
	else if (RPRElemIsBegin(elem))
	{
		int			e = elem->jump;
		RPRPatternElement *end = &c->el[e];
		int64		m = pike_copies(end);

		size = pike_group_size(c, i, e);
		vars = m * pike_seq_vars(c, i + 1, e);
		if (RPRElemCanEmptyLoop(end) || pike_group_is_frame(c, i, e))
			dom = 0;
		else
			dom = m * pike_seq_dom(c, i + 1, e);
	}
	else
	{
		PikeAltLayout L;

		pike_alt_layout(c, i, &L);
		size = L.size;
		vars = 0;
		dom = 0;
		for (int j = 0; j < L.nb; j++)
		{
			vars += pike_seq_vars(c, L.start[j], L.stop[j]);
			dom += pike_seq_dom(c, L.start[j], L.stop[j]);
		}
		pike_alt_free(&L);
	}

	pike_check_size(size);
	c->sizeOf[i] = size;
	c->varsOf[i] = Min(vars, PG_INT32_MAX);
	c->domOf[i] = Min(dom, PG_INT32_MAX);
}

static int64
pike_seq_size(RPRPikeCompiler *c, int lo, int hi)
{
	int64		size = 0;

	for (int i = lo; i < hi; i = pike_item_end(c->el, i) + 1)
	{
		pike_item_measure(c, i);
		size += c->sizeOf[i];
		pike_check_size(size);
	}
	return size;
}

static int64
pike_seq_vars(RPRPikeCompiler *c, int lo, int hi)
{
	int64		n = 0;

	for (int i = lo; i < hi; i = pike_item_end(c->el, i) + 1)
	{
		pike_item_measure(c, i);
		n = Min(n + c->varsOf[i], PG_INT32_MAX);
	}
	return n;
}

static int64
pike_seq_dom(RPRPikeCompiler *c, int lo, int hi)
{
	int64		n = 0;

	for (int i = lo; i < hi; i = pike_item_end(c->el, i) + 1)
	{
		pike_item_measure(c, i);
		n = Min(n + c->domOf[i], PG_INT32_MAX);
	}
	return n;
}

/***********************************************************************
 * Items: emission
 ***********************************************************************/

/*
 * Open a dominance frame instance: the j-th VAR of each copy gets class
 * domBase + j, so its copy is told by its pc.  Without room for the classes
 * the instance has none.
 */
static void
pike_frame_open(RPRPikeCompiler *c, int64 width)
{
	if (width > 0 && c->numClasses + width < RPR_PIKE_NOCLASS)
	{
		c->domOn = true;
		c->domBase = c->numClasses;
		c->numClasses += (int32) width;
	}
	else
		c->domOn = false;
	c->domJ = 0;
}

typedef struct PikeVarArg
{
	RPRVarId	varId;
	bool		frame;
} PikeVarArg;

static void
pike_var_copy(RPRPikeCompiler *c, void *arg)
{
	PikeVarArg *v = (PikeVarArg *) arg;

	if (v->frame)
		c->domJ = 0;
	pike_emit_var(c, v->varId);
}

static void
pike_emit_var_item(RPRPikeCompiler *c, int i)
{
	RPRPatternElement *q = &c->el[i];
	bool		inf = RPRElemIsUnbounded(q);
	bool		reluctant = RPRElemIsReluctant(q);
	int64		m = pike_copies(q);
	int64		rest = c->sizeOf[i];
	bool		saveOn = c->domOn;
	int32		saveBase = c->domBase;
	int32		saveJ = c->domJ;
	PikeVarArg	v;

	if (q->min == 1 && q->max == 1)
	{
		pike_emit_var(c, q->varId);
		return;
	}
	if (m == 0)
		return;

	v.varId = q->varId;
	v.frame = pike_var_is_frame(q);
	if (v.frame)
		pike_frame_open(c, 1);

	if (q->min == 0)
	{
		int			len = 1 + pike_seg(rest - 1, PIKE_SPLIT_BITS);

		pike_emit_split(c, reluctant, 0, rest - len);
		rest -= len;
	}

	/* below min; equal copies unless an enclosing frame numbers each */
	if (q->min > 1)
	{
		if (v.frame || !c->domOn)
			pike_emit_run(c, pike_var_copy, &v, q->min - 1, 1);
		else
			for (int64 k = 1; k < q->min; k++)
				pike_var_copy(c, &v);
		rest -= q->min - 1;
	}

	/* copies [max(min,1), m-1]: VAR, SPLIT(next, end) */
	for (int64 k = Max(q->min, 1); k < m; k++)
	{
		int			len = 1 + pike_seg(rest - 2, PIKE_SPLIT_BITS);

		if ((k & 0xFFFF) == 0)
			CHECK_FOR_INTERRUPTS();
		pike_var_copy(c, &v);
		pike_emit_split(c, reluctant, 0, rest - 1 - len);
		rest -= 1 + len;
	}

	/* copy m */
	pike_var_copy(c, &v);
	if (inf)
		pike_emit_split(c, reluctant, -2, 0);
	Assert(rest == (inf ? 2 : 1));

	if (v.frame)
	{
		c->domOn = saveOn;
		c->domBase = saveBase;
		c->domJ = saveJ;
	}
}

typedef struct PikeGroupArg
{
	int			b;
	int			e;
	bool		frame;
} PikeGroupArg;

static void
pike_group_body(RPRPikeCompiler *c, void *arg)
{
	PikeGroupArg *g = (PikeGroupArg *) arg;

	if (g->frame)
		c->domJ = 0;
	pike_emit_seq(c, g->b + 1, g->e);
}

static void
pike_emit_group_item(RPRPikeCompiler *c, int b)
{
	int			e = c->el[b].jump;
	RPRPatternElement *end = &c->el[e];
	bool		el = RPRElemCanEmptyLoop(end);
	bool		inf = RPRElemIsUnbounded(end);
	bool		reluctant = RPRElemIsReluctant(end);
	int64		m = pike_copies(end);
	int64		rest = c->sizeOf[b];
	int64		body;
	bool		saveOn = c->domOn;
	int32		saveBase = c->domBase;
	int32		saveJ = c->domJ;
	PikeGroupArg g;

	check_stack_depth();

	if (m == 0)
		return;

	body = pike_seq_size(c, b + 1, e);
	g.b = b;
	g.e = e;
	g.frame = pike_group_is_frame(c, b, e);
	if (g.frame)
		pike_frame_open(c, pike_seq_dom(c, b + 1, e));
	else if (el)
		c->domOn = false;

	if (end->min == 0)
	{
		int			len = 1 + pike_seg(rest - 1, PIKE_SPLIT_BITS);

		pike_emit_split(c, reluctant, 0, rest - len);
		rest -= len;
	}

	if (el)
	{
		int16		loop = c->loopOfEnd[e];
		int			len0 = pike_end_len(loop, 0, 0);
		uint8		base = 0;

		Assert(loop >= 0);
		pike_word(c, RPR_PIKE_W_MARK | ((uint32) (uint16) loop << 4));
		rest--;

		if (RPRElemIsEmptyPreferred(end))
			base |= RPR_PIKE_END_EMPTYPREF;
		if (reluctant)
			base |= RPR_PIKE_END_RELUCTANT;
		if (RPRElemIsEmptyLast(end))
			base |= RPR_PIKE_END_EMPTYLAST;

		for (int64 k = 1; k <= m; k++)
		{
			uint8		flags = base;
			int64		x;
			int64		y;
			int			len;

			CHECK_FOR_INTERRUPTS();
			if (k >= end->min)
				flags |= RPR_PIKE_END_CANEXIT;
			if (inf || k < end->max)
				flags |= RPR_PIKE_END_CANLOOP;

			if (k < m)
			{
				len = len0 + pike_seg(rest - body - len0, PIKE_END_BITS);
				x = 0;
				y = rest - body - len;
			}
			else
			{
				len = (int) (rest - body);
				x = inf ? -(body + len) : 0;
				y = 0;
			}
			Assert(pike_end_len(loop, x, y) == len);
			pike_group_body(c, &g);
			pike_emit_end(c, flags, loop, x, y);
			rest -= body + len;
		}
	}
	else
	{
		if (end->min > 1)
		{
			if ((g.frame || !c->domOn) && !pike_seq_has_frame(c, b + 1, e))
				pike_emit_run(c, pike_group_body, &g, end->min - 1, body);
			else
				for (int64 k = 1; k < end->min; k++)
				{
					CHECK_FOR_INTERRUPTS();
					pike_group_body(c, &g);
				}
			rest -= (end->min - 1) * body;
		}

		/* copies [max(min,1), m-1]: body, SPLIT(next, end) */
		for (int64 k = Max(end->min, 1); k < m; k++)
		{
			int			len = 1 + pike_seg(rest - body - 1, PIKE_SPLIT_BITS);

			CHECK_FOR_INTERRUPTS();
			pike_group_body(c, &g);
			pike_emit_split(c, reluctant, 0, rest - body - len);
			rest -= body + len;
		}

		/* copy m */
		pike_group_body(c, &g);
		rest -= body;
		if (inf)
		{
			Assert(rest == 1 || rest == 2);
			pike_emit_split(c, reluctant, -(body + rest), 0);
			rest = 0;
		}
		Assert(rest == 0);
	}

	if (g.frame || el)
	{
		c->domOn = saveOn;
		c->domBase = saveBase;
		c->domJ = saveJ;
	}
}

static void
pike_emit_alt_item(RPRPikeCompiler *c, int a)
{
	PikeAltLayout L;

	check_stack_depth();

	pike_alt_layout(c, a, &L);

	for (int j = 0; j < L.nb - 1; j++)
	{
		int64		x;
		int64		y;

		pike_alt_split_ops(&L, j, &x, &y);
		Assert(pike_split_len(x, y) == L.slen[j]);
		pike_emit_split(c, false, x, y);
	}

	for (int j = 0; j < L.nb; j++)
	{
		pike_emit_seq(c, L.start[j], L.stop[j]);
		if (j < L.nb - 1)
		{
			int64		dist = 0;

			for (int k = j + 1; k < L.nb; k++)
				dist += L.bsize[k] + L.jlen[k];
			Assert(pike_jmp_len(dist) == L.jlen[j]);
			pike_emit_jmp(c, dist);
		}
	}

	pike_alt_free(&L);
}

static void
pike_emit_seq(RPRPikeCompiler *c, int lo, int hi)
{
	check_stack_depth();

	for (int i = lo; i < hi; i = pike_item_end(c->el, i) + 1)
	{
		RPRPatternElement *elem = &c->el[i];

		pike_item_measure(c, i);
		if (RPRElemIsVar(elem))
			pike_emit_var_item(c, i);
		else if (RPRElemIsBegin(elem))
			pike_emit_group_item(c, i);
		else
			pike_emit_alt_item(c, i);
	}
}

/*
 * buildRPRPikeProgram
 *		Unroll the element array into pattern->pikeBlocks/pikeArrays.
 *
 * Called by buildRPRPattern() at plan time, so the limits below raise at
 * planning, independent of the data.
 */
void
buildRPRPikeProgram(RPRPattern *pattern, bool mergeEnabled)
{
	RPRPikeCompiler c;
	HASHCTL		ctl;
	int			n = pattern->numElements;
	int64		total;
	int64		nb;
	int			levels;

	Assert(n >= 1 && RPRElemIsFin(&pattern->elements[n - 1]));

	memset(&c, 0, sizeof(c));
	c.el = pattern->elements;
	c.sizeOf = palloc(sizeof(int64) * n);
	c.varsOf = palloc(sizeof(int64) * n);
	c.domOf = palloc(sizeof(int64) * n);
	c.loopOfEnd = palloc(sizeof(int16) * n);
	for (int i = 0; i < n; i++)
	{
		c.sizeOf[i] = -1;
		c.loopOfEnd[i] = -1;
	}

	/* sizes first: the limit raises before anything is built */
	total = pike_seq_size(&c, 0, n - 1) + 1;
	pike_check_size(total);

	c.capBlocks = 16;
	c.blocks = palloc(sizeof(uint32) * RPR_PIKE_BLOCK * c.capBlocks);
	c.capArrays = 16;
	c.arrays = palloc(sizeof(int32) * RPR_PIKE_BLOCK * c.capArrays);
	c.capCap = 1024;
	c.capBuf = palloc(sizeof(uint32) * c.capCap);

	ctl.keysize = sizeof(uint32) * RPR_PIKE_BLOCK;
	ctl.entrysize = sizeof(PikeBlockEnt);
	ctl.hcxt = CurrentMemoryContext;
	c.blockHash = hash_create("RPR pike blocks", 256, &ctl,
							  HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
	ctl.keysize = sizeof(int32) * RPR_PIKE_BLOCK;
	ctl.entrysize = sizeof(PikeArrayEnt);
	c.arrayHash = hash_create("RPR pike arrays", 64, &ctl,
							  HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);

	pike_emit_seq(&c, 0, n - 1);
	pike_word(&c, RPR_PIKE_W_MATCH);
	Assert(c.pc == total);

	/* fill the last block, then close the arrays up to a single root */
	while (c.curN != 0)
		pike_word(&c, RPR_PIKE_W_NONE);
	nb = (total + RPR_PIKE_BLOCK - 1) / RPR_PIKE_BLOCK;
	levels = 0;
	while (((int64) 1 << (RPR_PIKE_BLOCK_BITS * levels)) < nb)
		levels++;
	for (int l = 0; l < levels; l++)
	{
		if (c.pendN[l] > 0)
		{
			while (c.pendN[l] < RPR_PIKE_BLOCK)
				c.pend[l][c.pendN[l]++] = 0;
			c.pendN[l] = 0;
			pike_push_entry(&c, l + 1, pike_intern_array(&c, c.pend[l]));
		}
	}
	Assert(c.pendN[levels] == 1);

	pattern->numPikeInsts = (int32) total;
	pattern->numPikeBlocks = c.nBlocks;
	pattern->pikeBlocks = c.blocks;
	pattern->numPikeArrays = c.nArrays;
	pattern->pikeArrays = c.arrays;
	pattern->pikeLevels = levels;
	pattern->pikeRoot = c.pend[levels][0];
	pattern->numPikeVarInsts = (int32) pike_seq_vars(&c, 0, n - 1);
	pattern->numPikeLoops = c.numLoops;
	pattern->pikeStartPc = 0;
	pattern->pikeMergeEnabled = mergeEnabled;
	pattern->numPikeDomClasses = c.numClasses;

	hash_destroy(c.blockHash);
	hash_destroy(c.arrayHash);
	pfree(c.capBuf);
	pfree(c.sizeOf);
	pfree(c.varsOf);
	pfree(c.domOf);
	pfree(c.loopOfEnd);
}
