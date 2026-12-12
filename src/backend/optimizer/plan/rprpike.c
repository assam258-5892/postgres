/*-------------------------------------------------------------------------
 *
 * rprpike.c
 *	  Compile a row pattern element array into a Pike VM program.
 *
 * Used when debug_rpr_engine = pike (prototype).  Every quantifier copy gets
 * its own instructions, so a thread is just a program counter parked on a
 * VAR.  Nullable groups carry the NFA engine's empty-iteration guard as
 * MARK/END instructions.  The executor side is execRPRPike.c, which cites
 * the Pike VM description followed here.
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

/* Limits (Oracle ORA-62518 bound; pc fits int16) */
#define RPR_PIKE_MAX_QUANT	200
#define RPR_PIKE_MAX_PROG	PG_INT16_MAX

typedef struct RPRPikeCompiler
{
	RPRPattern *pattern;
	RPRPikeInst *insts;
	int32		n;
	int32		cap;
	int16	   *loopOfEnd;		/* [numElements] END elem idx -> loopId, -1 */
	int32		numLoops;
	int32		numVarInsts;

	/*
	 * Dominance frame: the nearest unbounded loop with min >= 2 whose copies
	 * hold VARs.  A VAR emitted in copy k gets (frame, k); the frame id is
	 * turned into a dense class after compilation.
	 */
	bool		domOn;
	int16		domFrame;
	int16		domRank;
	int32		numFrames;
} RPRPikeCompiler;

static RPRPikePc pike_compile_seq(RPRPikeCompiler *c, int lo, int hi,
								  RPRPikePc cont);

/***********************************************************************
 * Compiler: element array -> program
 ***********************************************************************/

/*
 * pike_check_bounds
 *		Reject finite quantifier bounds above RPR_PIKE_MAX_QUANT.
 */
static void
pike_check_bounds(RPRPattern *pattern)
{
	for (int i = 0; i < pattern->numElements; i++)
	{
		RPRPatternElement *elem = &pattern->elements[i];
		int32		bound;

		if (!RPRElemIsVar(elem) && !RPRElemIsEnd(elem))
			continue;

		if (!RPRElemIsUnbounded(elem) && elem->max > RPR_PIKE_MAX_QUANT)
			bound = elem->max;
		else if (elem->min > RPR_PIKE_MAX_QUANT)
			bound = elem->min;
		else
			continue;

		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("row pattern quantifier bound %d exceeds the maximum of %d",
						bound, RPR_PIKE_MAX_QUANT),
				 errdetail("This limit applies when debug_rpr_engine is \"pike\".")));
	}
}

/*
 * pike_emit
 *		Append one instruction and return its pc.  The array may move, so a
 *		caller never holds an RPRPikeInst pointer across this call.
 */
static RPRPikePc
pike_emit(RPRPikeCompiler *c, RPRPikeOp op)
{
	RPRPikeInst *inst;

	if (c->n >= RPR_PIKE_MAX_PROG)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("row pattern program exceeds the maximum of %d instructions",
						RPR_PIKE_MAX_PROG),
				 errdetail("This limit applies when debug_rpr_engine is \"pike\".")));

	if (c->n == c->cap)
	{
		c->cap = Min(c->cap * 2, RPR_PIKE_MAX_PROG);
		c->insts = repalloc(c->insts, sizeof(RPRPikeInst) * c->cap);
	}

	inst = &c->insts[c->n];
	memset(inst, 0, sizeof(RPRPikeInst));
	inst->op = op;
	inst->loopId = -1;
	inst->x = -1;
	inst->y = -1;

	inst->domClass = -1;
	if (op == RPR_PIKE_VAR)
	{
		c->numVarInsts++;
		if (c->domOn)
		{
			inst->domClass = c->domFrame;
			inst->domRank = c->domRank;
		}
	}

	return (RPRPikePc) c->n++;
}

/* SPLIT preferring "more" when greedy and "less" when reluctant */
static RPRPikePc
pike_split(RPRPikeCompiler *c, bool reluctant, RPRPikePc more, RPRPikePc less)
{
	RPRPikePc	pc = pike_emit(c, RPR_PIKE_SPLIT);

	c->insts[pc].x = reluctant ? less : more;
	c->insts[pc].y = reluctant ? more : less;
	return pc;
}

/* Patch the "more" operand of a SPLIT built by pike_split */
static void
pike_split_set_more(RPRPikeCompiler *c, RPRPikePc pc, bool reluctant,
					RPRPikePc more)
{
	if (reluctant)
		c->insts[pc].y = more;
	else
		c->insts[pc].x = more;
}

/*
 * pike_compile_var
 *		Unroll VAR{min,max}: copy k consumes the k-th row; copy m of an
 *		unbounded quantifier stands for every count >= m and loops to itself.
 */
static RPRPikePc
pike_compile_var(RPRPikeCompiler *c, int i, RPRPikePc cont)
{
	RPRPatternElement *elem = &c->pattern->elements[i];
	bool		reluctant = RPRElemIsReluctant(elem);
	bool		inf = RPRElemIsUnbounded(elem);
	int32		m;
	RPRPikePc	next = -1;
	RPRPikePc	entry;
	bool		frame;
	bool		saveOn;
	int16		saveFrame;
	int16		saveRank;

	if (elem->min == 1 && elem->max == 1)
	{
		RPRPikePc	v = pike_emit(c, RPR_PIKE_VAR);

		c->insts[v].varId = elem->varId;
		c->insts[v].x = cont;
		return v;
	}

	m = inf ? Max(elem->min, 1) : elem->max;

	saveOn = c->domOn;
	saveFrame = c->domFrame;
	saveRank = c->domRank;
	frame = inf && elem->min >= 2;
	if (frame)
	{
		c->domOn = true;
		c->domFrame = c->numFrames++;
	}

	for (int32 k = m; k >= 1; k--)
	{
		RPRPikePc	v;
		RPRPikePc	x;

		if (frame)
			c->domRank = k;
		v = pike_emit(c, RPR_PIKE_VAR);

		c->insts[v].varId = elem->varId;

		if (k < elem->min)
			x = next;			/* below min: must take copy k+1 */
		else if (!inf && k >= elem->max)
			x = cont;			/* reached max: must exit */
		else
			x = pike_split(c, reluctant, (k < m) ? next : v, cont);

		c->insts[v].x = x;
		next = v;
	}

	c->domOn = saveOn;
	c->domFrame = saveFrame;
	c->domRank = saveRank;

	entry = next;
	if (elem->min == 0)
	{
		/* unbounded: copy 1's continuation is already SPLIT(V1, cont) */
		if (inf)
			entry = c->insts[next].x;
		else
			entry = pike_split(c, reluctant, entry, cont);
	}
	return entry;
}

/* Does BEGIN b .. END e contain a group that can loop on an empty body? */
static bool
pike_body_has_nullable(RPRPikeCompiler *c, int b, int e)
{
	for (int i = b + 1; i < e; i++)
	{
		RPRPatternElement *elem = &c->pattern->elements[i];

		if (RPRElemIsEnd(elem) && RPRElemCanEmptyLoop(elem))
			return true;
	}
	return false;
}

/*
 * pike_assign_dom_classes
 *		Turn frame ids into dense classes: the j-th VAR of a frame's copy k
 *		gets class (frame, j) and rank k.  Copies are emitted contiguously
 *		and compiled alike, so j lines up across copies; a frame whose
 *		copies disagree is dropped.
 */
static int32
pike_assign_dom_classes(RPRPikeCompiler *c)
{
	int32		nf = c->numFrames;
	int16	   *curRank;
	int32	   *cnt;
	int32	   *width;
	int32	   *offset;
	bool	   *bad;
	int32	   *ord;
	int32		total = 0;

	if (nf == 0)
		return 0;

	curRank = palloc(sizeof(int16) * nf);
	cnt = palloc0(sizeof(int32) * nf);
	width = palloc(sizeof(int32) * nf);
	offset = palloc(sizeof(int32) * nf);
	bad = palloc0(sizeof(bool) * nf);
	ord = palloc(sizeof(int32) * c->n);
	for (int f = 0; f < nf; f++)
	{
		curRank[f] = -1;
		width[f] = -1;
	}

	for (int32 pc = 0; pc < c->n; pc++)
	{
		RPRPikeInst *inst = &c->insts[pc];
		int16		f = inst->domClass;

		if (inst->op != RPR_PIKE_VAR || f < 0)
			continue;
		if (curRank[f] != inst->domRank)
		{
			if (curRank[f] >= 0)
			{
				if (width[f] >= 0 && width[f] != cnt[f])
					bad[f] = true;
				width[f] = cnt[f];
			}
			curRank[f] = inst->domRank;
			cnt[f] = 0;
		}
		ord[pc] = cnt[f]++;
	}
	for (int f = 0; f < nf; f++)
	{
		if (width[f] >= 0 && width[f] != cnt[f])
			bad[f] = true;
		width[f] = Max(width[f], cnt[f]);
		offset[f] = total;
		if (!bad[f])
			total += width[f];
	}

	for (int32 pc = 0; pc < c->n; pc++)
	{
		RPRPikeInst *inst = &c->insts[pc];
		int16		f = inst->domClass;

		if (inst->op != RPR_PIKE_VAR || f < 0)
			continue;
		if (bad[f])
		{
			inst->domClass = -1;
			inst->domRank = 0;
		}
		else
			inst->domClass = (int16) (offset[f] + ord[pc]);
	}

	pfree(curRank);
	pfree(cnt);
	pfree(width);
	pfree(offset);
	pfree(bad);
	pfree(ord);
	return total;
}

/*
 * pike_compile_group
 *		Unroll BEGIN b .. END e.  A nullable group gets an END instruction per
 *		copy and a MARK on entry, carrying the NFA engine's cycle guard.
 */
static RPRPikePc
pike_compile_group(RPRPikeCompiler *c, int b, int e, RPRPikePc cont)
{
	RPRPatternElement *end = &c->pattern->elements[e];
	bool		el = RPRElemCanEmptyLoop(end);
	bool		ep = RPRElemIsEmptyPreferred(end);
	bool		reluctant = RPRElemIsReluctant(end);
	bool		inf = RPRElemIsUnbounded(end);
	int32		min = end->min;
	int32		max = end->max;
	int32		m;
	int16		loop = -1;
	RPRPikePc	next = -1;
	RPRPikePc	entry;
	bool		frame;
	bool		saveOn = c->domOn;
	int16		saveFrame = c->domFrame;
	int16		saveRank = c->domRank;

	check_stack_depth();

	Assert(RPRElemIsBegin(&c->pattern->elements[b]));
	Assert(RPRElemIsEnd(end));

	if (el)
	{
		if (c->loopOfEnd[e] < 0)
			c->loopOfEnd[e] = c->numLoops++;
		loop = c->loopOfEnd[e];
	}

	m = inf ? Max(min, 1) : max;

	/* A nullable group, or one holding one, is never a dominance frame */
	frame = !el && inf && min >= 2 && !pike_body_has_nullable(c, b, e);
	if (frame)
	{
		c->domOn = true;
		c->domFrame = c->numFrames++;
	}
	else if (el)
		c->domOn = false;

	for (int32 k = m; k >= 1; k--)
	{
		bool		canexit = (k >= min);
		bool		canloop = inf || k < max;
		bool		patchSelf = false;
		RPRPikePc	t;
		RPRPikePc	s;

		if (el)
		{
			uint8		flags = 0;

			if (canexit)
				flags |= RPR_PIKE_END_CANEXIT;
			if (canloop)
				flags |= RPR_PIKE_END_CANLOOP;
			if (ep)
				flags |= RPR_PIKE_END_EMPTYPREF;
			if (reluctant)
				flags |= RPR_PIKE_END_RELUCTANT;
			if (RPRElemIsEmptyLast(end))
				flags |= RPR_PIKE_END_EMPTYLAST;

			t = pike_emit(c, RPR_PIKE_END);
			c->insts[t].loopId = loop;
			c->insts[t].flags = flags;
			c->insts[t].y = cont;
			c->insts[t].x = (k < m) ? next : -1;
			patchSelf = (k == m && inf);
		}
		else if (!canexit)
			t = next;			/* below min: straight into copy k+1 */
		else if (!canloop)
			t = cont;			/* at max */
		else if (k < m)
			t = pike_split(c, reluctant, next, cont);
		else
		{
			t = pike_split(c, reluctant, -1, cont);
			patchSelf = true;
		}

		if (frame)
			c->domRank = k;
		s = pike_compile_seq(c, b + 1, e, t);

		if (patchSelf)
		{
			if (el)
				c->insts[t].x = s;
			else
				pike_split_set_more(c, t, reluctant, s);
		}
		next = s;
	}

	c->domOn = saveOn;
	c->domFrame = saveFrame;
	c->domRank = saveRank;

	entry = next;
	if (el)
	{
		RPRPikePc	mk = pike_emit(c, RPR_PIKE_MARK);

		c->insts[mk].loopId = loop;
		c->insts[mk].x = entry;
		entry = mk;
	}
	if (min == 0)
		entry = pike_split(c, reluctant, entry, cont);
	return entry;
}

/*
 * pike_compile_alt
 *		Compile every branch with the same continuation and chain the entries
 *		with SPLIT so that branch 0 has the highest priority.
 */
static RPRPikePc
pike_compile_alt(RPRPikeCompiler *c, int a, RPRPikePc cont)
{
	RPRPatternElement *elements = c->pattern->elements;
	RPRPikePc  *entries;
	int			nbranch = 0;
	int			cap = 4;
	int			start = elements[a].next;
	int			sep = elements[a].jump;
	RPRPikePc	e;

	check_stack_depth();

	Assert(start == a + 1);
	entries = palloc(sizeof(RPRPikePc) * cap);

	while (sep != RPR_ELEMIDX_INVALID)
	{
		Assert(RPRElemIsSep(&elements[sep]));

		if (nbranch == cap)
		{
			cap *= 2;
			entries = repalloc(entries, sizeof(RPRPikePc) * cap);
		}
		entries[nbranch++] = pike_compile_seq(c, start, sep, cont);

		start = sep + 1;
		Assert(elements[sep].jump == RPR_ELEMIDX_INVALID ||
			   elements[sep].next == start);
		sep = elements[sep].jump;
	}

	Assert(nbranch >= 1);
	e = entries[nbranch - 1];
	for (int j = nbranch - 2; j >= 0; j--)
	{
		RPRPikePc	s = pike_emit(c, RPR_PIKE_SPLIT);

		c->insts[s].x = entries[j];
		c->insts[s].y = e;
		e = s;
	}

	pfree(entries);
	return e;
}

/*
 * pike_compile_seq
 *		Compile the items in [lo, hi) back to front, threading the
 *		continuation; returns the entry pc.
 */
static RPRPikePc
pike_compile_seq(RPRPikeCompiler *c, int lo, int hi, RPRPikePc cont)
{
	RPRPatternElement *elements = c->pattern->elements;
	int		   *starts;
	int			nitems = 0;
	int			i = lo;

	check_stack_depth();

	starts = palloc(sizeof(int) * Max(hi - lo, 1));

	/* Collect item starts; an item is a VAR, BEGIN..END, or ALT..last SEP */
	while (i < hi)
	{
		RPRPatternElement *elem = &elements[i];

		starts[nitems++] = i;

		if (RPRElemIsVar(elem))
			i++;
		else if (RPRElemIsBegin(elem))
			i = elem->jump + 1;
		else if (RPRElemIsAlt(elem))
		{
			int			sep = elem->jump;

			while (elements[sep].jump != RPR_ELEMIDX_INVALID)
				sep = elements[sep].jump;
			i = sep + 1;
		}
		else
			elog(ERROR, "unexpected row pattern element %d at position %d",
				 elem->varId, i);
	}
	Assert(i == hi);

	for (int j = nitems - 1; j >= 0; j--)
	{
		RPRPatternElement *elem = &elements[starts[j]];

		if (RPRElemIsVar(elem))
			cont = pike_compile_var(c, starts[j], cont);
		else if (RPRElemIsBegin(elem))
			cont = pike_compile_group(c, starts[j], elem->jump, cont);
		else
			cont = pike_compile_alt(c, starts[j], cont);
	}

	pfree(starts);
	return cont;
}


/*
 * buildRPRPikeProgram
 *		Unroll the element array into pattern->pikeInsts.
 *
 * Called by buildRPRPattern() at plan time, so the limits below raise at
 * planning, independent of the data.
 */
void
buildRPRPikeProgram(RPRPattern *pattern, bool mergeEnabled)
{
	RPRPikeCompiler c;
	RPRPikePc	match;

	Assert(pattern->numElements >= 1 &&
		   RPRElemIsFin(&pattern->elements[pattern->numElements - 1]));

	pike_check_bounds(pattern);

	c.pattern = pattern;
	c.cap = Max(pattern->numElements * 2, 16);
	c.insts = palloc(sizeof(RPRPikeInst) * c.cap);
	c.n = 0;
	c.loopOfEnd = palloc(sizeof(int16) * pattern->numElements);
	for (int i = 0; i < pattern->numElements; i++)
		c.loopOfEnd[i] = -1;
	c.numLoops = 0;
	c.numVarInsts = 0;
	c.domOn = false;
	c.domFrame = -1;
	c.domRank = 0;
	c.numFrames = 0;

	match = pike_emit(&c, RPR_PIKE_MATCH);
	pattern->pikeStartPc = pike_compile_seq(&c, 0, pattern->numElements - 1,
											match);
	pfree(c.loopOfEnd);

	pattern->numPikeInsts = c.n;
	pattern->pikeInsts = c.insts;
	pattern->numPikeVarInsts = c.numVarInsts;
	pattern->numPikeLoops = c.numLoops;
	pattern->pikeMergeEnabled = mergeEnabled;
	pattern->numPikeDomClasses = pike_assign_dom_classes(&c);
}
