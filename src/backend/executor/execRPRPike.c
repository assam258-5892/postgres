/*-------------------------------------------------------------------------
 *
 * execRPRPike.c
 *	  Pike VM prototype engine for Row Pattern Recognition.
 *
 * Selected with debug_rpr_engine = pike at plan time.  The planner unrolls
 * the element array into a program (optimizer/plan/rprpike.c): every
 * quantifier copy gets its own instructions, so a thread is just a program
 * counter parked on a VAR.
 * Within one advance, parked threads are deduplicated by pc and intermediate
 * instructions are memoised by (pc, mark version).  Nullable groups keep the
 * current engine's empty-iteration guard as MARK/END instructions, so the
 * epsilon-closure order equals the NFA engine's DFS order.
 *
 * Contexts, SKIP handling, frame bounds and lazy DEFINE evaluation are shared
 * with execRPR.c.  Under the same conditions as context absorption, threads
 * of a newer context are dropped when an older unmatched context holds the
 * same pc.
 *
 * The Pike VM follows Russ Cox, "Regular Expression Matching: the Virtual
 * Machine Approach", https://swtch.com/~rsc/regexp/regexp2.html.
 *
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/backend/executor/execRPRPike.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "common/int.h"
#include "executor/execRPR.h"
#include "miscadmin.h"
#include "nodes/bitmapset.h"
#include "optimizer/rpr.h"
#include "utils/memutils.h"

typedef struct RPRPikeProgram
{
	RPRPikeInst *insts;
	int32		numInsts;
	int32		numVarInsts;	/* capacity of every thread list */
	int32		numLoops;		/* nullable groups (distinct END elements) */
	RPRPikePc	startPc;
	bool		mergeEnabled;	/* cross-context pc merge allowed */

	/* closure scratch, executor lifetime */
	bitmapword *marks;			/* numLoops bits */
	int32		markWords;
	bool		marksDirty;		/* some mark set since last clear */
	uint32	   *visitedVer;		/* [numInsts] memo stamp */
	uint32		curVer;
	RPRPikePc  *stack;			/* explicit DFS stack */
	int32		stackCap;
	uint32		iterCount;		/* for CHECK_FOR_INTERRUPTS */
	RPRPikePc  *dense;			/* new thread list being built */
	int32		ndense;
	int32	   *sparse;			/* [numInsts] index into dense */
	uint32	   *mergeStamp;		/* [numInsts] cross-context merge */
	uint32		curMergeStamp;
	int32		numDomClasses;
	uint32	   *domStamp;		/* [numDomClasses] valid for curMergeStamp */
	int16	   *domBest;		/* [numDomClasses] highest rank held */
} RPRPikeProgram;

/* Never dereferenced; only its address marks a context live or matched */
RPRNFAState RPRPikeLiveMarker;

#define PIKE_WORDNUM(x)	((x) / BITS_PER_BITMAPWORD)
#define PIKE_BITNUM(x)	((x) % BITS_PER_BITMAPWORD)


/*
 * ExecRPRPikeInit
 *		Point at the planner's program and allocate the closure scratch in
 *		the query context.  Called from ExecInitWindowAgg.
 */
void
ExecRPRPikeInit(WindowAggState *winstate)
{
	RPRPattern *pattern = winstate->rpPattern;
	MemoryContext oldcxt;
	RPRPikeProgram *p;

	Assert(pattern->numPikeInsts > 0);

	oldcxt = MemoryContextSwitchTo(winstate->ss.ps.state->es_query_cxt);

	p = palloc0(sizeof(RPRPikeProgram));
	p->insts = pattern->pikeInsts;
	p->numInsts = pattern->numPikeInsts;
	p->numVarInsts = pattern->numPikeVarInsts;
	p->numLoops = pattern->numPikeLoops;
	p->startPc = pattern->pikeStartPc;
	p->mergeEnabled = pattern->pikeMergeEnabled;

	p->markWords = PIKE_WORDNUM(Max(p->numLoops, 1) - 1) + 1;
	p->marks = palloc0(sizeof(bitmapword) * p->markWords);
	p->marksDirty = false;
	p->visitedVer = palloc0(sizeof(uint32) * p->numInsts);
	p->curVer = 1;
	p->stackCap = p->numInsts + 1;
	p->stack = palloc(sizeof(RPRPikePc) * p->stackCap);
	p->dense = palloc(sizeof(RPRPikePc) * Max(p->numVarInsts, 1));
	p->ndense = 0;
	p->sparse = palloc0(sizeof(int32) * p->numInsts);
	p->mergeStamp = palloc0(sizeof(uint32) * p->numInsts);
	p->curMergeStamp = 0;
	p->numDomClasses = pattern->numPikeDomClasses;
	p->domStamp = palloc0(sizeof(uint32) * Max(p->numDomClasses, 1));
	p->domBest = palloc0(sizeof(int16) * Max(p->numDomClasses, 1));

	MemoryContextSwitchTo(oldcxt);

	winstate->pikeProg = p;
}


/***********************************************************************
 * Runtime
 ***********************************************************************/

static inline void
pike_bump_version(RPRPikeProgram *p)
{
	if (++p->curVer == 0)
	{
		memset(p->visitedVer, 0, sizeof(uint32) * p->numInsts);
		p->curVer = 1;
	}
}

/* Marks are per source thread; clearing changes the memo key */
static inline void
pike_clear_marks(RPRPikeProgram *p)
{
	if (p->marksDirty)
	{
		memset(p->marks, 0, sizeof(bitmapword) * p->markWords);
		p->marksDirty = false;
		pike_bump_version(p);
	}
}

static inline bool
pike_is_marked(RPRPikeProgram *p, int16 loop)
{
	return (p->marks[PIKE_WORDNUM(loop)] &
			((bitmapword) 1 << PIKE_BITNUM(loop))) != 0;
}

static inline void
pike_set_mark(RPRPikeProgram *p, int16 loop)
{
	p->marks[PIKE_WORDNUM(loop)] |= ((bitmapword) 1 << PIKE_BITNUM(loop));
	p->marksDirty = true;
	pike_bump_version(p);
}

static inline void
pike_push(RPRPikeProgram *p, int *sp, RPRPikePc pc)
{
	if (*sp == p->stackCap)
	{
		p->stackCap *= 2;
		p->stack = repalloc(p->stack, sizeof(RPRPikePc) * p->stackCap);
	}
	p->stack[(*sp)++] = pc;
}

/* Add a VAR thread to the list being built unless its pc is already there */
static void
pike_park(WindowAggState *winstate, RPRPikeProgram *p, RPRPikePc pc)
{
	int32		idx = p->sparse[pc];

	if (idx < p->ndense && p->dense[idx] == pc)
	{
		winstate->nfaStatesMerged++;
		return;
	}

	Assert(p->ndense < p->numVarInsts);
	p->sparse[pc] = p->ndense;
	p->dense[p->ndense++] = pc;

	winstate->nfaStatesActive++;
	winstate->nfaStatesTotalCreated++;
	winstate->nfaStatesMax = Max(winstate->nfaStatesMax,
								 winstate->nfaStatesActive);
}

static void
pike_record_match(RPRNFAContext *ctx, int64 currentPos)
{
	Assert(!ctx->matchUpdated);

	ctx->matchEndRow = currentPos;
	ctx->matchedState = &RPRPikeLiveMarker;
	ctx->matchUpdated = true;
}

/*
 * pike_closure
 *		Epsilon closure from pc0 in priority (DFS) order.  The second operand
 *		is pushed and the first followed, which is the recursive DFS order.
 *		Reaching MATCH records the match and aborts.
 */
static void
pike_closure(WindowAggState *winstate, RPRPikeProgram *p, RPRNFAContext *ctx,
			 RPRPikePc pc0, int64 currentPos)
{
	int			sp = 0;

	pike_push(p, &sp, pc0);

	while (sp > 0)
	{
		RPRPikePc	pc = p->stack[--sp];
		bool		stop = false;

		while (!stop)
		{
			RPRPikeInst *inst;

			if ((++p->iterCount & 1023) == 0)
				CHECK_FOR_INTERRUPTS();

			Assert(pc >= 0 && pc < p->numInsts);

			if (p->visitedVer[pc] == p->curVer)
				break;
			p->visitedVer[pc] = p->curVer;
			inst = &p->insts[pc];

			switch ((RPRPikeOp) inst->op)
			{
				case RPR_PIKE_VAR:
					pike_park(winstate, p, pc);
					stop = true;
					break;

				case RPR_PIKE_MATCH:
					pike_record_match(ctx, currentPos);
					return;

				case RPR_PIKE_SPLIT:
					pike_push(p, &sp, inst->y);
					pc = inst->x;
					break;

				case RPR_PIKE_MARK:
					if (!pike_is_marked(p, inst->loopId))
						pike_set_mark(p, inst->loopId);
					pc = inst->x;
					break;

				case RPR_PIKE_END:
					if (pike_is_marked(p, inst->loopId))
					{
						/* empty iteration at or above min stops the loop */
						if (inst->flags & RPR_PIKE_END_CANEXIT)
						{
							pc = inst->y;
							break;
						}
						/* below min: fall through to the must-loop path */
					}
					else
						pike_set_mark(p, inst->loopId);

					if (!(inst->flags & RPR_PIKE_END_CANEXIT))
					{
						/* below min: loop, plus fast-forward exit */
						if (inst->flags & RPR_PIKE_END_EMPTYPREF)
						{
							pike_push(p, &sp, inst->x);
							pc = inst->y;
						}
						else
						{
							pike_push(p, &sp, inst->y);
							pc = inst->x;
						}
					}
					else if (!(inst->flags & RPR_PIKE_END_CANLOOP))
						pc = inst->y;
					else if (inst->flags & RPR_PIKE_END_RELUCTANT)
					{
						pike_push(p, &sp, inst->x);
						pc = inst->y;
					}
					else
					{
						pike_push(p, &sp, inst->y);
						pc = inst->x;
					}
					break;
			}
		}
	}
}

/*
 * pike_advance_from
 *		Rebuild ctx's thread list from the sources (each continuing at its
 *		VAR's x), or from startPc when src is NULL.
 */
static void
pike_advance_from(WindowAggState *winstate, RPRNFAContext *ctx,
				  const RPRPikePc *src, int nsrc, RPRPikePc startPc,
				  int64 currentPos)
{
	RPRPikeProgram *p = winstate->pikeProg;

	ctx->matchUpdated = false;
	p->ndense = 0;
	pike_clear_marks(p);
	pike_bump_version(p);

	if (src == NULL)
		pike_closure(winstate, p, ctx, startPc, currentPos);
	else
	{
		for (int i = 0; i < nsrc; i++)
		{
			if (i > 0)
				pike_clear_marks(p);
			pike_closure(winstate, p, ctx, p->insts[src[i]].x, currentPos);

			/* lower-priority sources are dropped once a match is recorded */
			if (ctx->matchUpdated)
				break;
		}
	}

	winstate->nfaStatesActive -= nsrc;

	memcpy(ctx->pikeThreads, p->dense, sizeof(RPRPikePc) * p->ndense);
	ctx->pikeNThreads = p->ndense;
	ctx->states = (p->ndense > 0) ? &RPRPikeLiveMarker : NULL;
}

/* Keep the threads whose VAR matches the current row */
static void
pike_match(WindowAggState *winstate, RPRNFAContext *ctx,
		   RPRVarMatch *varMatched)
{
	RPRPikeProgram *p = winstate->pikeProg;
	int32		n = 0;

	for (int32 i = 0; i < ctx->pikeNThreads; i++)
	{
		RPRPikePc	pc = ctx->pikeThreads[i];

		Assert(p->insts[pc].op == RPR_PIKE_VAR);

		if (ExecRPREvalVar(winstate, p->insts[pc].varId, varMatched))
			ctx->pikeThreads[n++] = pc;
		else
			winstate->nfaStatesActive--;
	}

	ctx->pikeNThreads = n;
	ctx->states = (n > 0) ? &RPRPikeLiveMarker : NULL;
}

/* Drop all threads but keep any recorded match */
static void
pike_kill_threads(WindowAggState *winstate, RPRNFAContext *ctx)
{
	winstate->nfaStatesActive -= ctx->pikeNThreads;
	ctx->pikeNThreads = 0;
	ctx->states = NULL;
}

/*
 * pike_merge_contexts
 *		Drop a newer context's thread when an older context with no recorded
 *		match holds the same pc, or a later copy of the same unbounded loop
 *		(dominance); free a context left with nothing.
 */
static void
pike_merge_contexts(WindowAggState *winstate)
{
	RPRPikeProgram *p = winstate->pikeProg;
	RPRNFAContext *ctx;
	RPRNFAContext *next;
	uint32		stamp;

	if (++p->curMergeStamp == 0)
	{
		memset(p->mergeStamp, 0, sizeof(uint32) * p->numInsts);
		memset(p->domStamp, 0, sizeof(uint32) * Max(p->numDomClasses, 1));
		p->curMergeStamp = 1;
	}
	stamp = p->curMergeStamp;

	for (ctx = winstate->nfaContext; ctx != NULL; ctx = next)
	{
		int32		n = 0;

		next = ctx->next;

		if (ctx->pikeNThreads == 0)
			continue;

		for (int32 i = 0; i < ctx->pikeNThreads; i++)
		{
			RPRPikePc	pc = ctx->pikeThreads[i];
			int16		cls = p->insts[pc].domClass;

			if (p->mergeStamp[pc] == stamp ||
				(cls >= 0 && p->domStamp[cls] == stamp &&
				 p->domBest[cls] >= p->insts[pc].domRank))
			{
				winstate->nfaStatesMerged++;
				winstate->nfaStatesActive--;
			}
			else
				ctx->pikeThreads[n++] = pc;
		}
		ctx->pikeNThreads = n;

		if (n == 0)
		{
			ctx->states = NULL;
			if (ctx->matchedState == NULL)
			{
				int64		absorbedLen;

				Assert(ctx != winstate->nfaContext);
				absorbedLen = ctx->lastProcessedRow - ctx->matchStartRow + 1;
				ExecRPRFreeContext(winstate, ctx);
				ExecRPRRecordContextAbsorbed(winstate, absorbedLen);
			}
			continue;
		}

		if (ctx->matchedState == NULL)
		{
			for (int32 i = 0; i < n; i++)
			{
				RPRPikePc	pc = ctx->pikeThreads[i];
				int16		cls = p->insts[pc].domClass;

				p->mergeStamp[pc] = stamp;
				if (cls < 0)
					continue;
				if (p->domStamp[cls] != stamp)
				{
					p->domStamp[cls] = stamp;
					p->domBest[cls] = p->insts[pc].domRank;
				}
				else
					p->domBest[cls] = Max(p->domBest[cls], p->insts[pc].domRank);
			}
		}
	}
}


/***********************************************************************
 * Entry points, dispatched from execRPR.c
 ***********************************************************************/

/*
 * ExecRPRPikeStartContext
 *		Start a context at startPos and run its initial closure.
 */
RPRNFAContext *
ExecRPRPikeStartContext(WindowAggState *winstate, int64 startPos)
{
	RPRNFAContext *ctx;
	RPRPikeProgram *p;

	p = winstate->pikeProg;
	Assert(p != NULL);

	ctx = ExecRPRMakeContext(winstate);
	if (ctx->pikeThreads == NULL)
		ctx->pikeThreads = MemoryContextAlloc(winstate->partcontext,
											  sizeof(RPRPikePc) *
											  Max(p->numVarInsts, 1));
	ctx->pikeNThreads = 0;
	ctx->matchStartRow = startPos;

	ExecRPRLinkContextTail(winstate, ctx);

	/* An initial closure reaching MATCH records the empty match */
	pike_advance_from(winstate, ctx, NULL, 0, p->startPc, startPos - 1);

	return ctx;
}

/*
 * ExecRPRPikeProcessRow
 *		Match, advance, then merge across contexts for one row.
 */
void
ExecRPRPikeProcessRow(WindowAggState *winstate, int64 currentPos)
{
	RPRVarMatch *varMatched = winstate->nfaVarMatched;
	int64		frameOffset = -1;

	Assert(winstate->pikeProg != NULL);

	if (!(winstate->frameOptions & FRAMEOPTION_END_UNBOUNDED_FOLLOWING))
		frameOffset = DatumGetInt64(winstate->endOffsetValue);

	CHECK_FOR_INTERRUPTS();

	/* Phase 1: match */
	for (RPRNFAContext *ctx = winstate->nfaContext; ctx != NULL; ctx = ctx->next)
	{
		if (ctx->states == NULL)
			continue;

		if (frameOffset >= 0)
		{
			int64		ctxFrameEnd;

			if (pg_add_s64_overflow(ctx->matchStartRow, frameOffset,
									&ctxFrameEnd) ||
				pg_add_s64_overflow(ctxFrameEnd, 1, &ctxFrameEnd))
				ctxFrameEnd = PG_INT64_MAX;

			Assert(currentPos <= ctxFrameEnd);

			if (currentPos == ctxFrameEnd)
			{
				/* frame boundary: drop threads, lastProcessedRow unchanged */
				pike_kill_threads(winstate, ctx);
				continue;
			}
		}

		Assert(ctx != winstate->nfaContext ||
			   ctx->matchStartRow == winstate->nav_match_start);

		ExecRPRInvalidateDependentVars(winstate, ctx, currentPos);

		pike_match(winstate, ctx, varMatched);
		ctx->lastProcessedRow = currentPos;
	}

	/* Phase 3: advance */
	for (RPRNFAContext *ctx = winstate->nfaContext; ctx != NULL; ctx = ctx->next)
	{
		if (ctx->states == NULL)
			continue;

		pike_advance_from(winstate, ctx, ctx->pikeThreads, ctx->pikeNThreads,
						  -1, currentPos);

		if (ctx->matchUpdated && winstate->rpSkipTo == ST_PAST_LAST_ROW)
			ExecRPRPruneSkippedContexts(winstate, ctx);
	}

	/* Phase 4: cross-context pc merge */
	if (winstate->pikeProg->mergeEnabled)
		pike_merge_contexts(winstate);
}

/*
 * ExecRPRPikeFinalizeAllContexts
 *		Partition end: drop every thread; recorded matches stay.
 */
void
ExecRPRPikeFinalizeAllContexts(WindowAggState *winstate, int64 lastPos)
{
	for (RPRNFAContext *ctx = winstate->nfaContext; ctx != NULL; ctx = ctx->next)
	{
		CHECK_FOR_INTERRUPTS();

		if (ctx->states != NULL)
		{
			pike_kill_threads(winstate, ctx);
			ctx->matchUpdated = false;
		}
	}
}

/*
 * ExecRPRPikeReleaseThreads
 *		Called by ExecRPRFreeContext before the common code, which must not
 *		see the liveness markers.
 */
void
ExecRPRPikeReleaseThreads(WindowAggState *winstate, RPRNFAContext *ctx)
{
	winstate->nfaStatesActive -= ctx->pikeNThreads;
	ctx->pikeNThreads = 0;
	ctx->states = NULL;
	ctx->matchedState = NULL;
}
