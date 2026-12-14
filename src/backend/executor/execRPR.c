/*-------------------------------------------------------------------------
 *
 * execRPR.c
 *	  NFA-based Row Pattern Recognition engine for window functions.
 *
 * This file implements the NFA execution engine for the ROWS BETWEEN
 * PATTERN clause (SQL Standard Feature R020: Row Pattern Recognition in
 * Window Functions).
 *
 * The engine executes the compiled RPRPattern structure directly, avoiding
 * regex compilation overhead.  It is called by nodeWindowAgg.c and exposes
 * the interface declared in executor/execRPR.h.
 *
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/backend/executor/execRPR.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "common/int.h"
#include "executor/execRPR.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "optimizer/rpr.h"
#include "port/pg_bitutils.h"
#include "utils/memutils.h"

/*
 * For the design and execution model of the NFA engine implemented
 * in this file, see src/backend/executor/README.rpr.
 */

/* Bitmap macros for NFA cycle detection (cf. bitmapset.c, tidbitmap.c) */
#define WORDNUM(x)	((x) / BITS_PER_BITMAPWORD)
#define BITNUM(x)	((x) % BITS_PER_BITMAPWORD)

/*
 * Set the visited bit for elemIdx and update the high-water marks
 * (nfaVisitedMin/MaxWord) so that the next reset only has to clear
 * the touched range instead of the full nfaVisitedEnds bitmap.
 * nfaVisitedCount counts the bits set since that reset; the join memo uses
 * it in place of the bitmap (see nfa_join_seen()).
 */
static inline void
nfa_mark_visited(WindowAggState *winstate, int16 elemIdx)
{
	int16		w = WORDNUM(elemIdx);
	bitmapword	bit = (bitmapword) 1 << BITNUM(elemIdx);

	if ((winstate->nfaVisitedEnds[w] & bit) == 0)
	{
		winstate->nfaVisitedEnds[w] |= bit;
		winstate->nfaVisitedCount++;
	}
	winstate->nfaVisitedMinWord = Min(winstate->nfaVisitedMinWord, w);
	winstate->nfaVisitedMaxWord = Max(winstate->nfaVisitedMaxWord, w);
}

/*
 * Clear the visited bitmap before a DFS expansion.  Only the range touched
 * since the previous reset (tracked via the high-water marks updated in
 * nfa_mark_visited) needs to be cleared.
 */
static inline void
nfa_reset_visited(WindowAggState *winstate)
{
	if (winstate->nfaVisitedMaxWord >= winstate->nfaVisitedMinWord)
	{
		memset(&winstate->nfaVisitedEnds[winstate->nfaVisitedMinWord], 0,
			   sizeof(bitmapword) *
			   (winstate->nfaVisitedMaxWord -
				winstate->nfaVisitedMinWord + 1));
		winstate->nfaVisitedMinWord = PG_INT16_MAX;
		winstate->nfaVisitedMaxWord = -1;
	}
	winstate->nfaVisitedCount = 0;
}

/*
 * A group entered through its BEGIN has consumed nothing yet in this
 * iteration, and the DFS that follows takes only epsilon transitions, so any
 * arrival at the group's END within it is an empty iteration.  Mark the END
 * now: its arrival-time mark comes too late for the first arrival, and the
 * cycle guard would otherwise let an empty first iteration at count >= min
 * loop back (TR 19075-5 7.2.8).  A loop-back arrives at the END first, so
 * only entry through BEGIN needs this.
 */
static inline void
nfa_mark_group_entered(WindowAggState *winstate, RPRPatternElement *begin)
{
	RPRPatternElement *end = &winstate->rpPattern->elements[begin->jump];

	Assert(RPRElemIsBegin(begin));
	Assert(RPRElemIsEnd(end) && end->depth == begin->depth);

	if (RPRElemCanEmptyLoop(end))
		nfa_mark_visited(winstate, begin->jump);
}

/* Kinds of RPRNFAStep: what the expansion does with the step's state */
#define RPR_STEP_EXPAND		0	/* take the epsilon transitions out of it */
#define RPR_STEP_ROUTE		1	/* it arrived on its element: park or expand */
#define RPR_STEP_PARK		2	/* keep it for the next row */
#define RPR_STEP_ENTER		3	/* enter the group whose BEGIN is arg */
#define RPR_STEP_ALT		4	/* expand the ALT branch starting at arg2 */

/*
 * What nfa_expand() does on each element, decided once per pattern: the
 * op an EXPAND or ROUTE step on it runs (RPRElemAct.ops).  The flags fixed
 * by the pattern are folded into the op, so a case needs no test for them.
 * PARK, ENTER and ALT steps are ops of their own, numbered as their kinds.
 *   OPT[_REL]       route to a min-0 VAR: park or skip
 *   VAR[_REL]       expand a VAR that matched: loop, exit or both by count
 *   VAR_LOOP[_REL]  the same for an unbounded min-0 VAR: always both
 *   END[_REL], END_LOOP[_REL]  likewise for a group that cannot loop empty
 *   END_NULL        a nullable group's END, with the cycle guard
 *   END_NULL_LOOP[_REL]  one unbounded with min <= 1: the guard always exits
 *   END_NULL_EL[_REL]    one with an EMPTY_LAST body: likewise
 */
#define RPR_OP_OPT				5
#define RPR_OP_OPT_REL			6
#define RPR_OP_VAR				7
#define RPR_OP_VAR_REL			8
#define RPR_OP_VAR_LOOP			9
#define RPR_OP_VAR_LOOP_REL		10
#define RPR_OP_FIN				11
#define RPR_OP_ALT				12
#define RPR_OP_BEGIN			13
#define RPR_OP_BEGIN_SKIP		14
#define RPR_OP_BEGIN_SKIP_REL	15
#define RPR_OP_END				16
#define RPR_OP_END_REL			17
#define RPR_OP_END_LOOP			18
#define RPR_OP_END_LOOP_REL		19
#define RPR_OP_END_NULL			20
#define RPR_OP_END_NULL_LOOP	21
#define RPR_OP_END_NULL_LOOP_REL	22
#define RPR_OP_END_NULL_EL		23
#define RPR_OP_END_NULL_EL_REL	24

/* Flags still read inside an op */
#define RPR_AF_JOIN			0x01
#define RPR_AF_RELUCTANT	0x02	/* END_NULL only */
#define RPR_AF_EMPTYLAST	0x08	/* END_NULL only */

/* Forward declarations */
static void nfa_state_created(WindowAggState *winstate);
static void nfa_state_dropped(WindowAggState *winstate);
static int32 nfa_state_count(WindowAggState *winstate, RPRNFAState *state);
static void nfa_state_set_count(WindowAggState *winstate, RPRNFAState *state,
								int32 count);
static void nfa_state_move(WindowAggState *winstate, RPRNFAState *state,
						   int16 targetIdx);
static void nfa_set_init(RPRStateSet *set, int64 numKeys, int leafKeys,
						 int ways);
static void nfa_set_clear(RPRStateSet *set, int way);
static void nfa_sets_begin(WindowAggState *winstate, int64 currentPos);
static void nfa_park(WindowAggState *winstate, RPRNFAContext *ctx,
					 const RPRElemAct *a,
					 RPRNFAState *state, RPRVarMatch *varMatched,
					 bool firstPathOnly);
static void nfa_add_matched_state(WindowAggState *winstate, RPRNFAContext *ctx,
								  int64 matchEndRow);
static void nfa_drop_states(WindowAggState *winstate, RPRNFAContext *ctx);

static RPRNFAContext *nfa_context_make(WindowAggState *winstate);
static void nfa_unlink_context(WindowAggState *winstate, RPRNFAContext *ctx);

static void nfa_update_length_stats(int64 count, NFALengthStats *stats, int64 newLen);
static void nfa_record_context_skipped(WindowAggState *winstate, int64 skippedLen);

static void nfa_prune_skipped_contexts(WindowAggState *winstate,
									   RPRNFAContext *ctx);

static inline bool nfa_eval_var_id(WindowAggState *winstate, int varId,
								   RPRVarMatch *varMatched);
static void nfa_push(WindowAggState *winstate, int *sp, uint8 kind,
					 RPRNFAState *state, int16 arg, int16 arg2);
static void nfa_expand(WindowAggState *winstate, RPRNFAContext *ctx,
					   RPRNFAStep *step, RPRVarMatch *varMatched,
					   bool firstPathOnly, int64 currentPos);
static void nfa_step(WindowAggState *winstate, RPRNFAContext *ctx,
					 RPRVarMatch *varMatched, int64 currentPos);
static bool nfa_first_path_reaches_var(WindowAggState *winstate,
									   RPRNFAState *head);
static void nfa_fast_finish(WindowAggState *winstate, RPRNFAContext *ctx,
							int64 endPos);

static void nfa_invalidate_dependent_vars(WindowAggState *winstate,
										  RPRNFAContext *ctx,
										  int64 currentPos);

/*
 * For each row every context takes one step: its states, which have consumed
 * the rows before, are expanded through epsilon transitions, and each VAR
 * reached is matched against the row; only the states that consume it are
 * kept.  Per-element advance behaviour is documented in README.rpr.
 *
 * A state is a value: its element and its state number.  A context keeps its
 * states in an array, in DFS order; the step builds the next array in
 * winstate->nfaBuild and runs the DFS on the explicit stack
 * winstate->nfaStack.
 */

/*
 * nfa_state_created
 * nfa_state_dropped
 *
 * Keep the EXPLAIN state counters.  A state is created where the expansion
 * forks one, and dropped where one ends without being parked.
 */
static inline void
nfa_state_created(WindowAggState *winstate)
{
	winstate->nfaStatesActive++;
	winstate->nfaStatesTotalCreated++;
	winstate->nfaStatesMax = Max(winstate->nfaStatesMax,
								 winstate->nfaStatesActive);
}

static inline void
nfa_state_dropped(WindowAggState *winstate)
{
	winstate->nfaStatesActive--;
}

/*
 * nfa_div
 *
 * n / div->d for 0 <= n < 2^63, by multiplying with the reciprocal computed
 * in nfa_divisor_init().
 */
static inline int64
nfa_div(const RPRDivisor *div, int64 n)
{
	Assert(n >= 0);
#ifdef HAVE_INT128
	if (div->d == 1)
		return n;
	return (int64) ((uint64) (((uint128) (uint64) n * div->magic) >> 64) >>
					div->shift);
#else
	return n / div->d;
#endif
}

/*
 * nfa_divisor_init
 *
 * Set up div to divide by d >= 1.
 */
static void
nfa_divisor_init(RPRDivisor *div, int64 d)
{
	Assert(d >= 1);
	div->d = d;
	div->magic = 0;
	div->shift = 0;
#ifdef HAVE_INT128
	if (d > 1)
	{
		int			l = pg_ceil_log2_64((uint64) d);

		/* Granlund-Montgomery: exact for every dividend below 2^63 */
		div->magic = (uint64) (((uint128) 1 << (63 + l)) / (uint64) d) + 1;
		div->shift = l - 1;
	}
#endif
}

/*
 * nfa_state_count
 *
 * The state's own count: the count of its VAR, or of the group whose BEGIN
 * or END it sits on.  It is the least significant digit of the state's
 * number within its element's block (see RPRStateBases()).
 */
static int32
nfa_state_count(WindowAggState *winstate, RPRNFAState *state)
{
	const RPRElemNumbering *num = &winstate->nfaNumbering[state->elemIdx];
	int64		n = state->stateNo - num->base;

	return (int32) (n - nfa_div(&num->radix, n) * num->radix.d);
}

/*
 * nfa_state_set_count
 *
 * Replace the state's own count.
 */
static void
nfa_state_set_count(WindowAggState *winstate, RPRNFAState *state, int32 count)
{
	Assert(count >= 0 &&
		   count < winstate->nfaNumbering[state->elemIdx].radix.d);
	state->stateNo += count - nfa_state_count(winstate, state);
}

/*
 * nfa_state_move
 *
 * Put the state on targetIdx, carrying the enclosing groups' counts over.
 *
 * Only a group adds a level, so the target is one level in (a group's body,
 * entered from its BEGIN or looped back to from its END), on the same level,
 * or one level out (the END closing the source's group).  Going in, the
 * source's own count, the group's, becomes the innermost enclosing count and
 * the target's own starts at zero.  On the same level the source's own count
 * is dropped and the target's starts at zero.  Going out, the source's own
 * count is dropped and the group's count becomes the END's own.
 */
static void
nfa_state_move(WindowAggState *winstate, RPRNFAState *state, int16 targetIdx)
{
	RPRPatternElement *elements = winstate->rpPattern->elements;
	int			srcDepth = elements[state->elemIdx].depth;
	int			dstDepth = elements[targetIdx].depth;
	const RPRElemNumbering *src = &winstate->nfaNumbering[state->elemIdx];
	const RPRElemNumbering *dst = &winstate->nfaNumbering[targetIdx];
	int64		n = state->stateNo - src->base;

	if (dstDepth == srcDepth + 1)
	{
		Assert(RPRElemIsBegin(&elements[state->elemIdx]) ||
			   RPRElemIsEnd(&elements[state->elemIdx]));
		n *= dst->radix.d;
	}
	else if (dstDepth == srcDepth)
		n = nfa_div(&src->radix, n) * dst->radix.d;
	else
	{
		Assert(dstDepth + 1 == srcDepth &&
			   RPRElemIsEnd(&elements[targetIdx]));
		n = nfa_div(&src->radix, n);
	}

	state->elemIdx = targetIdx;
	state->stateNo = dst->base + n;
}

/*
 * nfa_state_exit_to
 *
 * Move state out of its construct and onto targetIdx, then
 * return the target element.  Callers route from there.
 *
 * Centralizes two conventions whose violations are silent:
 *
 * - Count-clear: the exited construct's count does not travel with the
 *   state, so the next occupant of that level enters at zero (asserted on
 *   entry by nfa_expand()).
 * - Arrival increment: landing on an END completes one iteration (the count
 *   stops growing where RPRCountIncrement() says).
 */
static RPRPatternElement *
nfa_state_exit_to(WindowAggState *winstate, RPRNFAState *state,
				  int16 targetIdx)
{
	RPRPattern *pattern = winstate->rpPattern;
	RPRPatternElement *targetElem;

	nfa_state_move(winstate, state, targetIdx);
	targetElem = &pattern->elements[targetIdx];

	if (RPRElemIsEnd(targetElem))
	{
		int32		count = nfa_state_count(winstate, state);

		RPRCountIncrement(targetElem, count);
		Assert(RPRElemWithinMax(targetElem, count));
		nfa_state_set_count(winstate, state, count);
	}

	return targetElem;
}

/*
 * Moves along a precomputed edge: nfa_state_move() and nfa_state_exit_to()
 * with the depth comparison and the numbering lookups done in advance.
 */
#define RPR_EDGE_NONE		0
#define RPR_EDGE_IN			1	/* one level in: n * dst radix */
#define RPR_EDGE_SAME		2	/* same level: (n / src radix) * dst radix */
#define RPR_EDGE_OUT		3	/* one level out, onto the END: n / src radix */

static inline void
nfa_edge_move(RPRNFAState *state, const RPRElemEdge *e)
{
	int64		n = state->stateNo - e->srcBase;

	Assert(e->kind != RPR_EDGE_NONE);
	if (e->kind == RPR_EDGE_IN)
		n *= e->dstRadix;
	else if (e->kind == RPR_EDGE_SAME)
		n = nfa_div(e->srcDiv, n) * e->dstRadix;
	else
		n = nfa_div(e->srcDiv, n);
	state->elemIdx = e->dst;
	state->stateNo = e->dstBase + n;
}

static inline void
nfa_edge_exit(RPRNFAState *state, const RPRElemEdge *e)
{
	nfa_edge_move(state, e);
	if (e->toEnd)
	{
		int64		n = state->stateNo - e->dstBase;

		/* RPRCountIncrement(): the count is the lowest digit */
		if (n - nfa_div(e->dstDiv, n) * e->dstDiv->d < e->clamp)
			state->stateNo++;
	}
}

/* The state's own count, read through its element's action */
static inline int32
nfa_act_count(const RPRElemAct *a, const RPRNFAState *state)
{
	int64		n = state->stateNo - a->base;

	if (a->countMask >= 0)
		return (int32) (n & a->countMask);
	return (int32) (n - nfa_div(a->div, n) * a->div->d);
}

/*
 * State sets
 *
 * Two states are equal exactly when their numbers are: the number covers the
 * element and the counts of the element and its enclosing groups, and
 * nothing else, since a construct's count leaves the number when the state
 * exits it.  That is nearly as fine as the future it stands for because of
 * where RPRCountIncrement() stops counting.  An unbounded quantifier's count
 * stops at Max(min, 1): RPRElemCanLoop() holds for every count and
 * RPRElemCanExit() for every count >= min, so two states that differ only
 * above min behave identically from here on, and the clamp makes them equal.
 * The floor of 1 keeps count 0 apart from count 1 for a min-0 quantifier; no
 * reader decides on that difference.  Every reader of a count that decides
 * something is unaffected by the clamp: RPRElemCanLoop/CanExit (constant above
 * min, and the clamp never lowers a count below min), the cycle guard in
 * nfa_expand() (CanExit, and below min counts still advance one by one), the
 * count-clear asserts (read 0 only), and the RPRElemWithinMax() asserts
 * (always true for an unbounded element).  Without the clamp a diverging
 * unbounded pattern that never reaches FIN, (A{2,} B)+ C with C never true for
 * instance, keeps O(n^2) states that differ only above min.
 *
 * A set keeps leaves of exactly one cache line, each holding a bit per
 * state number (RPR_SET_LEAF_STATES of them) or, for the dominance map, an
 * int64 per key (RPR_MAP_LEAF_KEYS).  When one leaf covers the keys, the set
 * is that leaf.  Otherwise leaves hang off arrays of up to RPR_SET_FANOUT
 * entries: one array while the leaves number at most RPR_SET_FANOUT, a
 * second level of arrays beyond that, and so on.  The top array has only as
 * many entries as the keys need; arrays below it and leaves are allocated
 * when first reached.  A set remembers the lowest-array entries it filled:
 * it is cleared by unhooking those leaves onto a free list, from which they
 * are taken again, wiped, as entries are filled.
 */
#define RPR_SET_LEAF_STATES	(PG_CACHE_LINE_SIZE * BITS_PER_BYTE)
#define RPR_SET_LEAF_WORDS	(RPR_SET_LEAF_STATES / BITS_PER_BITMAPWORD)
#define RPR_MAP_LEAF_KEYS	(PG_CACHE_LINE_SIZE / sizeof(int64))
#define RPR_SET_FANOUT_BITS	10
#define RPR_SET_FANOUT		(1 << RPR_SET_FANOUT_BITS)

/* The ways of nfaSeen */
#define RPR_SEEN_CTX		0	/* reached by the stepping context */
#define RPR_SEEN_STEP		1	/* kept on this row by any context */

typedef union RPRSetLeaf
{
	bitmapword	bits[RPR_SET_LEAF_WORDS];
	int64		vals[RPR_MAP_LEAF_KEYS];
	union RPRSetLeaf *nextFree;
} RPRSetLeaf;

/* An empty leaf, from the free list if it has one */
static RPRSetLeaf *
nfa_set_get_leaf(RPRStateSet *set)
{
	RPRSetLeaf *leaf = (RPRSetLeaf *) set->freeLeaves;

	if (leaf != NULL)
		set->freeLeaves = leaf->nextFree;
	else
		leaf = MemoryContextAllocAligned(set->cxt, sizeof(RPRSetLeaf),
										 PG_CACHE_LINE_SIZE, 0);
	memset(leaf, 0, sizeof(RPRSetLeaf));
	return leaf;
}

/*
 * nfa_set_init
 *
 * Set up ways empty sets over keys 0 .. numKeys - 1, leafKeys of them per
 * leaf.  The sets share the arrays: an entry of a lowest array holds one
 * leaf pointer per way, so one walk finds a key in all of them.
 */
static void
nfa_set_init(RPRStateSet *set, int64 numKeys, int leafKeys, int ways)
{
	uint64		units;

	Assert(leafKeys > 0 && (leafKeys & (leafKeys - 1)) == 0);
	Assert(ways >= 1 && ways <= RPR_SET_MAX_WAYS);
	set->leafShift = pg_leftmost_one_pos32((uint32) leafKeys);
	set->ways = ways;
	units = (uint64) (numKeys - 1) / leafKeys + 1;

	set->cxt = AllocSetContextCreate(CurrentMemoryContext, "RPR state set",
									 ALLOCSET_DEFAULT_SIZES);
	set->levels = 0;
	set->topEntries = 0;
	set->freeLeaves = NULL;
	for (int w = 0; w < RPR_SET_MAX_WAYS; w++)
	{
		set->ntouched[w] = 0;
		set->maxtouched[w] = 0;
		set->touched[w] = NULL;
		set->rootDirty[w] = false;
	}

	/* Each level of arrays divides the leaves among RPR_SET_FANOUT entries */
	while (units > 1)
	{
		set->topEntries = (int) Min(units, RPR_SET_FANOUT);
		units = (units - 1) / RPR_SET_FANOUT + 1;
		set->levels++;
	}

	if (set->levels == 0)
	{
		RPRSetLeaf **root = MemoryContextAlloc(set->cxt,
											   sizeof(RPRSetLeaf *) * ways);

		for (int w = 0; w < ways; w++)
			root[w] = nfa_set_get_leaf(set);
		set->root = root;
	}
	else
	{
		set->root = MemoryContextAllocZero(set->cxt, sizeof(void *) *
										   (set->levels == 1 ? ways : 1) *
										   set->topEntries);
		for (int w = 0; w < ways; w++)
		{
			set->maxtouched[w] = 64;
			set->touched[w] = MemoryContextAlloc(set->cxt, sizeof(void **) *
												 set->maxtouched[w]);
		}
	}
}

/*
 * nfa_set_clear
 *
 * Empty one way: wipe its only leaf, or move the leaves filled in since the
 * last clear to the free list.
 */
static void
nfa_set_clear(RPRStateSet *set, int way)
{
	if (set->levels == 0)
	{
		if (set->rootDirty[way])
		{
			memset(((RPRSetLeaf **) set->root)[way], 0, sizeof(RPRSetLeaf));
			set->rootDirty[way] = false;
		}
		return;
	}

	for (int i = 0; i < set->ntouched[way]; i++)
	{
		RPRSetLeaf **entry = (RPRSetLeaf **) set->touched[way][i];

		(*entry)->nextFree = (RPRSetLeaf *) set->freeLeaves;
		set->freeLeaves = *entry;
		*entry = NULL;
	}
	set->ntouched[way] = 0;
}

/* Is one way empty? */
static inline bool
nfa_set_is_empty(RPRStateSet *set, int way)
{
	return set->levels == 0 ? !set->rootDirty[way] : set->ntouched[way] == 0;
}

/*
 * nfa_set_entry
 *
 * The lowest-array entry holding key, its leaf pointers one per way, or NULL
 * when its array is missing and create is false.
 */
static inline RPRSetLeaf **
nfa_set_entry(RPRStateSet *set, int64 key, bool create)
{
	uint64		unit = (uint64) key >> set->leafShift;
	void	  **node;

	if (set->levels == 0)
		return (RPRSetLeaf **) set->root;

	/* Walk the upper arrays, allocating those not reached before */
	node = (void **) set->root;
	for (int level = set->levels; level > 1; level--)
	{
		int			shift = RPR_SET_FANOUT_BITS * (level - 1);
		void	  **child = &node[unit >> shift];

		unit &= ((uint64) 1 << shift) - 1;
		if (*child == NULL)
		{
			if (!create)
				return NULL;
			*child = MemoryContextAllocZero(set->cxt, sizeof(void *) *
											(level == 2 ? set->ways : 1) *
											RPR_SET_FANOUT);
		}
		node = (void **) *child;
	}

	return (RPRSetLeaf **) &node[unit * set->ways];
}

/*
 * nfa_set_way_leaf
 *
 * The leaf of one way at entry, attached first when create is true.
 */
static inline RPRSetLeaf *
nfa_set_way_leaf(RPRStateSet *set, RPRSetLeaf **entry, int way, bool create)
{
	if (set->levels == 0)
	{
		if (create)
			set->rootDirty[way] = true;
	}
	else if (entry[way] == NULL && create)
	{
		if (set->ntouched[way] == set->maxtouched[way])
		{
			set->maxtouched[way] *= 2;
			set->touched[way] = repalloc(set->touched[way], sizeof(void **) *
										 set->maxtouched[way]);
		}
		set->touched[way][set->ntouched[way]++] = (void **) &entry[way];
		entry[way] = nfa_set_get_leaf(set);
	}
	return entry[way];
}

/* The leaf of one way holding key, or NULL as nfa_set_entry() says */
static RPRSetLeaf *
nfa_set_leaf(RPRStateSet *set, int way, int64 key, bool create)
{
	RPRSetLeaf **entry = nfa_set_entry(set, key, create);

	return entry == NULL ? NULL : nfa_set_way_leaf(set, entry, way, create);
}

/* Set n's bit in the leaf, and report whether it was set already */
static inline bool
nfa_leaf_test_and_set(RPRSetLeaf *leaf, int64 n)
{
	int			bit = (int) ((uint64) n & (RPR_SET_LEAF_STATES - 1));
	bitmapword	mask = (bitmapword) 1 << BITNUM(bit);

	if (leaf->bits[WORDNUM(bit)] & mask)
		return true;
	leaf->bits[WORDNUM(bit)] |= mask;
	return false;
}

/*
 * Dominance
 *
 * Under the conditions isMergeable stands for, a state is also dropped when
 * an older context parked one on this row that differs from it only in the
 * count of an unbounded quantifier, and has the higher count.  Every count
 * >= min is clamped to min and every count can loop, so the higher count can
 * take any path the lower one can, and the older context's match, which ends
 * after this row whenever such a path completes, skips the newer one.  Within
 * one context the lower count may rank first, so it is kept.
 *
 * The compared count is that of the VAR itself when it is unbounded with
 * min >= 2, else that of the innermost enclosing such group, provided no
 * group that can loop on an empty body encloses the VAR inside it or sits
 * inside it.  With a lower min there is nothing to compare; an empty body
 * would let the iterations differ in ways the count does not show.
 *
 * Two states differing only in that count share the number the state would
 * have with the count at zero, its start; between them the higher number has
 * the higher count.  nfaDomBest maps each start to the highest number an
 * older context parked, so a state is dominated when that is above its own.
 */
static bool
nfa_dom_quantifier(RPRPatternElement *elem)
{
	return RPRElemIsUnbounded(elem) && elem->min >= 2;
}

/* Does the group at BEGIN b hold a group that can loop on an empty body? */
static bool
nfa_dom_holds_nullable(RPRPattern *pattern, int b)
{
	for (int i = b + 1; i < pattern->elements[b].jump; i++)
	{
		RPRPatternElement *elem = &pattern->elements[i];

		if (RPRElemIsEnd(elem) && RPRElemCanEmptyLoop(elem))
			return true;
	}
	return false;
}

/*
 * nfa_dom_init
 *
 * Find each VAR's compared count, and report whether any VAR has one.
 */
static bool
nfa_dom_init(WindowAggState *winstate)
{
	RPRPattern *pattern = winstate->rpPattern;
	RPRPatternElement *elements = pattern->elements;
	int			groups[RPR_DEPTH_MAX + 1];	/* BEGIN of the body at a depth */
	int64		prod[RPR_DEPTH_MAX + 1];	/* as in RPRStateBases() */
	bool		any = false;

	prod[0] = 1;
	for (int i = 0; i < pattern->numElements; i++)
	{
		RPRPatternElement *elem = &elements[i];
		RPRElemNumbering *num = &winstate->nfaNumbering[i];

		if (RPRElemIsBegin(elem))
		{
			groups[elem->depth + 1] = i;
			prod[elem->depth + 1] = prod[elem->depth] * num->radix.d;
			continue;
		}
		if (!RPRElemIsVar(elem))
			continue;

		if (nfa_dom_quantifier(elem))
		{
			nfa_divisor_init(&num->domWeight, 1);
			nfa_divisor_init(&num->domRadix, num->radix.d);
			any = true;
			continue;
		}

		for (int d = elem->depth; d > 0; d--)
		{
			int			b = groups[d];

			if (RPRElemCanEmptyLoop(&elements[elements[b].jump]))
				break;
			if (nfa_dom_quantifier(&elements[b]) &&
				!nfa_dom_holds_nullable(pattern, b))
			{
				/* The digits below the group's: inner groups and the VAR */
				nfa_divisor_init(&num->domWeight,
								 prod[elem->depth] / prod[d] * num->radix.d);
				nfa_divisor_init(&num->domRadix,
								 winstate->nfaNumbering[b].radix.d);
				any = true;
				break;
			}
		}
	}
	return any;
}

/* The state's number with its compared count at zero */
static inline int64
nfa_dom_start(const RPRElemNumbering *num, int64 stateNo)
{
	int64		q = nfa_div(&num->domWeight, stateNo - num->base);
	int64		count = q - nfa_div(&num->domRadix, q) * num->domRadix.d;

	return stateNo - count * num->domWeight.d;
}

/*
 * nfa_dom_dominated
 *
 * Has an older context parked a state on this row that dominates this one?
 */
static bool
nfa_dom_dominated(WindowAggState *winstate, RPRNFAState *state)
{
	const RPRElemNumbering *num = &winstate->nfaNumbering[state->elemIdx];
	int64		start;
	RPRSetLeaf *leaf;

	if (num->domRadix.d == 0 || nfa_set_is_empty(&winstate->nfaDomBest, 0))
		return false;

	start = nfa_dom_start(num, state->stateNo);
	leaf = nfa_set_leaf(&winstate->nfaDomBest, 0, start, false);
	return leaf != NULL &&
		leaf->vals[start & (RPR_MAP_LEAF_KEYS - 1)] > state->stateNo + 1;
}

/*
 * nfa_dom_register
 *
 * Record the states the context just parked, for newer contexts to be
 * dominated by.
 */
static void
nfa_dom_register(WindowAggState *winstate, RPRNFAContext *ctx)
{
	for (int i = 0; i < ctx->nstates; i++)
	{
		RPRNFAState *st = &ctx->states[i];
		const RPRElemNumbering *num = &winstate->nfaNumbering[st->elemIdx];
		int64		start;
		int64	   *best;

		if (num->domRadix.d == 0)
			continue;

		start = nfa_dom_start(num, st->stateNo);
		best = &nfa_set_leaf(&winstate->nfaDomBest, 0, start, true)->
			vals[start & (RPR_MAP_LEAF_KEYS - 1)];
		*best = Max(*best, st->stateNo + 1);
	}
}

/*
 * Join memo
 *
 * An element that two or more epsilon edges lead to (RPR_ELEM_JOIN) can be
 * reached more than once in one expansion with the same state number.  The
 * subtree explored from an arrival depends only on its state number and on
 * which nullable ENDs are marked: nothing else read during the expansion
 * varies, the expansion stops once matchUpdated is set, and what it parks
 * feeds back only into duplicate elimination.  Marks are never cleared
 * within one source's DFS, so the successive bitmaps form a chain and the
 * number of bits set (nfaVisitedCount) identifies the bitmap.
 *
 * A second arrival with equal state number and marks is not nested in the
 * first one's subtree: reaching an element again without consuming a row
 * means looping back through an enclosing END, which either becomes marked
 * or, already marked, exits or counts up.  So the first subtree is complete,
 * and the second would repeat it exactly; it is dropped.  This keeps a run
 * of alternations with nullable branches, (A?|B?){k} C with C false, from
 * enumerating 2^k paths.
 *
 * Arrivals with no mark set are recorded for the whole context advance, as
 * the control states in nfaSeen are: such a subtree is the same in every
 * source's DFS.  Only min-0 VARs need recording here, since a VAR's state is
 * also what it parks; their epsilon arrivals carry count 0, apart from a
 * source VAR's count of at least 1.  Arrivals with marks set are recorded
 * for one source only.  Both ways of nfaJoin key a state number and a mark
 * count together as stateNo * nfaJoinRadix + count.
 */
#define RPR_JOIN_UNMARKED	0	/* way: no mark set, per context advance */
#define RPR_JOIN_MARKED		1	/* way: marks set, per source */

static bool
nfa_join_seen(WindowAggState *winstate, RPRNFAState *state)
{
	int			nmarks = winstate->nfaVisitedCount;
	int64		key;

	Assert(RPRElemIsJoin(&winstate->rpPattern->elements[state->elemIdx]));

	/* Without room for the mark count in the key, arrivals are not cut */
	if (nmarks > 0 && winstate->nfaJoinRadix == 1)
		return false;

	key = state->stateNo * winstate->nfaJoinRadix + nmarks;
	return nfa_leaf_test_and_set(nfa_set_leaf(&winstate->nfaJoin,
											  nmarks == 0 ? RPR_JOIN_UNMARKED :
											  RPR_JOIN_MARKED,
											  key, true),
								 key);
}

/*
 * nfa_sets_begin
 *
 * Start the sets for the context about to step.
 *
 * The context way of nfaSeen holds what this context reaches: its parked
 * states and the control states it has expanded.  When the pattern is
 * mergeable, the step way also spans the contexts advanced earlier on the
 * same row, oldest first, so a state an older context already parked is
 * dropped from the newer one: equal states have equal futures under the
 * conditions isMergeable stands for.  Anything else starts the step way
 * afresh.
 */
static void
nfa_sets_begin(WindowAggState *winstate, int64 currentPos)
{
	nfa_set_clear(&winstate->nfaSeen, RPR_SEEN_CTX);
	if (winstate->nfaHasJoin)
		nfa_set_clear(&winstate->nfaJoin, RPR_JOIN_UNMARKED);

	if (!winstate->rpPattern->isMergeable)
		return;

	if (winstate->nfaStepRow != currentPos)
	{
		nfa_set_clear(&winstate->nfaSeen, RPR_SEEN_STEP);
		if (winstate->nfaHasDom)
			nfa_set_clear(&winstate->nfaDomBest, 0);
		winstate->nfaStepRow = currentPos;
	}
}

/*
 * nfa_park
 *
 * The step has reached a VAR: match it against the current row, and keep the
 * state that consumes the row, unless one equal to it is already kept.
 * Earlier states have better lexical order (DFS order), so the kept one wins
 * and the new one is dropped.  Equal states are compared after consuming,
 * when both have read the same rows.
 */
static void
nfa_park(WindowAggState *winstate, RPRNFAContext *ctx, const RPRElemAct *a,
		 RPRNFAState *state, RPRVarMatch *varMatched, bool firstPathOnly)
{
	RPRSetLeaf **entry;
	bool		duplicate = false;
	bool		dominated = false;

	Assert(a == &winstate->nfaActs[state->elemIdx]);
	Assert(RPRElemIsVar(&winstate->rpPattern->elements[state->elemIdx]));

	/*
	 * The walk of nfa_fast_finish() stops at the first VAR, unevaluated;
	 * matchUpdated cuts every path after this one.
	 */
	if (firstPathOnly)
	{
		nfa_state_dropped(winstate);
		ctx->matchUpdated = true;
		return;
	}

	/*
	 * Nothing is kept once this step has recorded: a state kept here survives
	 * to the next row, where it could complete and replace the match that
	 * outranks it.
	 */
	Assert(!ctx->matchUpdated);

	if (!nfa_eval_var_id(winstate, a->varId, varMatched))
	{
		nfa_state_dropped(winstate);
		return;
	}

	/*
	 * Consume the row.  The VAR's own count is the least significant digit of
	 * its number, so counting is adding to the number.  An unbounded VAR's
	 * count stops at Max(min, 1), past which the value no longer matters; see
	 * "State sets".  incClamp is where RPRCountIncrement() stops.
	 */
	if (nfa_act_count(a, state) < a->incClamp)
		state->stateNo++;
	Assert(RPRElemWithinMax(&winstate->rpPattern->elements[state->elemIdx],
							nfa_act_count(a, state)));

	/* A state this context reached first outranks this one */
	entry = nfa_set_entry(&winstate->nfaSeen, state->stateNo, true);
	if (nfa_leaf_test_and_set(nfa_set_way_leaf(&winstate->nfaSeen, entry,
											   RPR_SEEN_CTX, true),
							  state->stateNo))
	{
		nfa_state_dropped(winstate);
		winstate->nfaStatesMerged++;
		return;
	}

	/*
	 * So does a state an older context kept on this row, equal or dominating.
	 */
	if (winstate->rpPattern->isMergeable)
	{
		if (nfa_leaf_test_and_set(nfa_set_way_leaf(&winstate->nfaSeen, entry,
												   RPR_SEEN_STEP, true),
								  state->stateNo))
			duplicate = true;
		else if (winstate->nfaHasDom && nfa_dom_dominated(winstate, state))
			dominated = true;
		if (duplicate || dominated)
			ctx->lostToOlder = true;
	}

	if (duplicate || dominated)
	{
		nfa_state_dropped(winstate);
		if (dominated)
			winstate->nfaStatesDominated++;
		else
			winstate->nfaStatesMerged++;
		return;
	}

	if (winstate->nfaBuildCount == winstate->nfaBuildMax)
	{
		winstate->nfaBuildMax *= 2;
		winstate->nfaBuild = repalloc_array(winstate->nfaBuild, RPRNFAState,
											winstate->nfaBuildMax);
	}
	winstate->nfaBuild[winstate->nfaBuildCount++] = *state;
}

/*
 * nfa_add_matched_state
 *
 * Record that a state reached FIN, replacing any previous match.  The state
 * that reached FIN stays counted as live until the match is replaced or the
 * context is freed.
 */
static void
nfa_add_matched_state(WindowAggState *winstate, RPRNFAContext *ctx,
					  int64 matchEndRow)
{
	/*
	 * One step records at most one match.  Once matchUpdated is set every
	 * pending step is dropped, so arriving here twice would mean a path that
	 * can reach FIN is not reading it.
	 */
	Assert(!ctx->matchUpdated);

	if (ctx->matched)
		nfa_state_dropped(winstate);

	ctx->matched = true;
	ctx->matchEndRow = matchEndRow;
	ctx->matchUpdated = true;
}

/*
 * nfa_drop_states
 *
 * Forget the context's parked states.
 */
static void
nfa_drop_states(WindowAggState *winstate, RPRNFAContext *ctx)
{
	winstate->nfaStatesActive -= ctx->nstates;
	ctx->nstates = 0;
}

/*
 * nfa_context_make
 *
 * Allocate an NFA context, reusing from free list if available.
 */
static RPRNFAContext *
nfa_context_make(WindowAggState *winstate)
{
	RPRNFAContext *ctx;

	if (winstate->nfaContextFree != NULL)
	{
		/* A recycled context keeps its states array */
		ctx = winstate->nfaContextFree;
		winstate->nfaContextFree = ctx->next;
	}
	else
	{
		/* Allocate in partition context for proper lifetime */
		ctx = MemoryContextAlloc(winstate->partcontext, sizeof(RPRNFAContext));
		ctx->states = NULL;
		ctx->maxstates = 0;
	}

	ctx->next = NULL;
	ctx->prev = NULL;
	ctx->nstates = 0;
	ctx->matchStartRow = -1;
	ctx->matchEndRow = -1;
	ctx->lastProcessedRow = -1;
	ctx->matched = false;
	ctx->matchUpdated = false;
	ctx->lostToOlder = false;

	/* Update statistics */
	winstate->nfaContextsActive++;
	winstate->nfaContextsTotalCreated++;
	winstate->nfaContextsMax = Max(winstate->nfaContextsMax,
								   winstate->nfaContextsActive);

	return ctx;
}

/*
 * nfa_unlink_context
 *
 * Remove a context from the doubly-linked active context list.
 * Updates head (nfaContext) and tail (nfaContextTail) as needed.
 */
static void
nfa_unlink_context(WindowAggState *winstate, RPRNFAContext *ctx)
{
	if (ctx->prev != NULL)
		ctx->prev->next = ctx->next;
	else
		winstate->nfaContext = ctx->next;	/* was head */

	if (ctx->next != NULL)
		ctx->next->prev = ctx->prev;
	else
		winstate->nfaContextTail = ctx->prev;	/* was tail */

	ctx->next = NULL;
	ctx->prev = NULL;
}

/*
 * nfa_update_length_stats
 *
 * Helper function to update min/max/total length statistics.
 * Called when tracking match/mismatch/skipped lengths.
 */
static void
nfa_update_length_stats(int64 count, NFALengthStats *stats, int64 newLen)
{
	if (count == 1)
	{
		stats->min = newLen;
		stats->max = newLen;
	}
	else
	{
		stats->min = Min(stats->min, newLen);
		stats->max = Max(stats->max, newLen);
	}
	stats->total += newLen;
}

/*
 * nfa_record_context_skipped
 *
 * Record a skipped context in statistics.
 */
static void
nfa_record_context_skipped(WindowAggState *winstate, int64 skippedLen)
{
	winstate->nfaContextsSkipped++;
	nfa_update_length_stats(winstate->nfaContextsSkipped,
							&winstate->nfaSkippedLen,
							skippedLen);
}

/*
 * nfa_prune_skipped_contexts
 *
 * Free the contexts that SKIP PAST LAST ROW makes unreachable.
 *
 * A context whose match runs to matchEndRow consumes every row through it, so
 * a later context that started inside that range can never produce an output
 * row.  Only contexts after ctx are freed, which is what lets the callers walk
 * the list forward.
 */
static void
nfa_prune_skipped_contexts(WindowAggState *winstate, RPRNFAContext *ctx)
{
	int64		matchEndRow = ctx->matchEndRow;

	Assert(winstate->rpSkipTo == ST_PAST_LAST_ROW);

	while (ctx->next != NULL &&
		   ctx->next->matchStartRow <= matchEndRow)
	{
		RPRNFAContext *nextCtx = ctx->next;
		int64		lastRow = nextCtx->lastProcessedRow;
		int64		skippedLen;

		Assert(nextCtx->matchStartRow > ctx->matchStartRow);

		/*
		 * A match that ends on this row prunes the contexts still running
		 * before they step on it: count them through that row.
		 */
		if (nextCtx->nstates > 0)
			lastRow = Max(lastRow, matchEndRow);
		Assert(lastRow >= nextCtx->matchStartRow);

		skippedLen = lastRow - nextCtx->matchStartRow + 1;
		nfa_record_context_skipped(winstate, skippedLen);

		ExecRPRFreeContext(winstate, nextCtx);
	}
}

/*
 * nfa_eval_var_id
 *
 * Evaluate if a VAR element matches the current row.
 *
 * varMatched is a per-row tri-state cache indexed by varId.  Evaluation is
 * lazy: the variable's DEFINE predicate is evaluated here the first time the
 * NFA consumes the variable (cache is RPR_VAR_UNEVALUATED), then cached, so a
 * variable that no active state tests at this row is never evaluated.  This
 * matches ISO/IEC 19075-5, where a Boolean condition is evaluated only with
 * the current row tentatively mapped to that variable.  A NULL varMatched
 * makes every VAR not match; nfa_step() is called that way to force a
 * mismatch at a frame boundary and at partition-end finalization.
 *
 * The caller must have set up the current row before consumption:
 * advance_reduced_frame_nfa() sets currentpos and nav_match_start,
 * rpr_prepare_row() sets ecxt_outertuple and invalidates the nav slot cache,
 * and nfa_invalidate_dependent_vars() reinstalls nav_match_start (and
 * invalidates the nav slot cache) for a context whose matchStartRow differs.
 *
 * Per ISO/IEC 19075-5 Feature R020, pattern variables not listed in DEFINE
 * are implicitly TRUE -- they match every row.  This is checked via
 * varId >= list_length.
 */
static inline bool
nfa_eval_var_id(WindowAggState *winstate, int varId, RPRVarMatch *varMatched)
{
	if (varMatched == NULL)
		return false;

	Assert(winstate->nfaNumDefine == list_length(winstate->defineClauseExprs));
	if (varId >= winstate->nfaNumDefine)
		return true;

	/* Lazily evaluate this variable's DEFINE predicate on first consumption. */
	if (unlikely(varMatched[varId] == RPR_VAR_UNEVALUATED))
	{
		ExprState  *exprState = list_nth(winstate->defineClauseExprs, varId);

		/*
		 * Free the previous predicate evaluation's storage.  A DEFINE
		 * predicate leaves nothing behind but the RPRVarMatch stored below --
		 * the navigation steps stabilize pass-by-ref results in this same
		 * context, and those are consumed before the predicate returns -- so
		 * resetting here is always safe and no caller has to arrange it.
		 */
		ResetExprContext(winstate->rprContext);

		if (ExecQual(exprState, winstate->rprContext))
			varMatched[varId] = RPR_VAR_TRUE;
		else
			varMatched[varId] = RPR_VAR_FALSE;
	}

	return (varMatched[varId] == RPR_VAR_TRUE);
}

/*
 * nfa_control_cut
 *
 * Whether an END, BEGIN or ALT arrival is cut, dropping the state.
 *
 * Expand a control state once per context advance.  The first arrival at an
 * END, BEGIN or ALT with a given state number comes first in DFS order, so
 * whatever a later arrival would park, the first has already parked ahead of
 * it.  That holds only while no nullable END is marked in this DFS: a mark
 * changes what the cycle guard lets through, so an arrival with marks set is
 * neither skipped nor recorded.  The step set is not consulted here: a
 * context started on this row may reach FIN with an empty match of its own
 * from a state an older context expanded, which merging at the parked VARs
 * would not have dropped.
 *
 * With marks set, an element several edges lead to is cut on a repeated
 * arrival for this source only; see "Join memo".  The cycle guard runs
 * first: an arrival at a marked END is an empty iteration whose exit belongs
 * at this very rank.
 */
static inline bool
nfa_control_cut(WindowAggState *winstate, RPRNFAState *st,
				const RPRElemAct *a)
{
	bool		cut;

	if (winstate->nfaVisitedMaxWord < winstate->nfaVisitedMinWord)
		cut = nfa_leaf_test_and_set(nfa_set_leaf(&winstate->nfaSeen,
												 RPR_SEEN_CTX,
												 st->stateNo, true),
									st->stateNo);
	else
		cut = (a->flags & RPR_AF_JOIN) && nfa_join_seen(winstate, st);
	if (cut)
	{
		nfa_state_dropped(winstate);
		winstate->nfaStatesMerged++;
	}
	return cut;
}

/*
 * nfa_push
 *
 * Push a step.  The expansion pops the step pushed last first, so a caller
 * pushes a state's successors in reverse of their preference.
 */
static void
nfa_push(WindowAggState *winstate, int *sp, uint8 kind, RPRNFAState *state,
		 int16 arg, int16 arg2)
{
	RPRNFAStep *step;

	if (*sp == winstate->nfaStackMax)
	{
		winstate->nfaStackMax *= 2;
		winstate->nfaStack = repalloc_array(winstate->nfaStack, RPRNFAStep,
											winstate->nfaStackMax);
	}
	step = &winstate->nfaStack[(*sp)++];
	step->state = *state;
	step->kind = kind;
	step->arg = arg;
	step->arg2 = arg2;
}

/*
 * nfa_expand
 *
 * Run the DFS of one source state through epsilon transitions, parking the
 * VAR states it reaches in DFS (lexical) order.
 *
 * Each step either hands its first successor straight on (cur) or ends; the
 * other successors wait on the stack, pushed in reverse of their preference.
 * A recorded match outranks everything still pending: once matchUpdated is
 * set, the remaining steps are dropped.
 */
static void
nfa_expand(WindowAggState *winstate, RPRNFAContext *ctx, RPRNFAStep *first,
		   RPRVarMatch *varMatched, bool firstPathOnly, int64 currentPos)
{
	const RPRElemAct *acts = winstate->nfaActs;
	RPRNFAStep	cur = *first;
	int			sp = 0;
	uint32		iter = 0;

	for (;;)
	{
		RPRNFAState *st = &cur.state;
		const RPRElemAct *a = &acts[st->elemIdx];
		RPRNFAState fork;
		bool		next = true;
		uint8		op;
		int32		count;

		if ((++iter & 1023) == 0)
			CHECK_FOR_INTERRUPTS();

		if (ctx->matchUpdated)
		{
			winstate->nfaStatesActive -= sp + 1;
			return;
		}

		/* EXPAND and ROUTE take the element's own op; see RPRElemAct */
		op = cur.kind;
		if (op <= RPR_STEP_ROUTE)
			op = a->ops[op];

		switch (op)
		{
			case RPR_STEP_PARK:
		park_cur:
				/* VAR ops jump here to skip another pass through the loop */
				nfa_park(winstate, ctx, a, st, varMatched, firstPathOnly);
				next = false;
				break;

			case RPR_STEP_ENTER:
				nfa_mark_group_entered(winstate,
									   &winstate->rpPattern->elements[cur.arg]);
				nfa_edge_move(st, &acts[cur.arg].eNext);
				cur.kind = RPR_STEP_ROUTE;
				break;

			case RPR_STEP_ALT:

				/*
				 * Branches are enumerated in preference order: this step
				 * expands one branch and leaves the next one pending.  Once a
				 * branch records a match the pending ones are dropped, since
				 * a later branch would either reach FIN in this same DFS and
				 * replace the preferred match, or park states that complete
				 * on a later row and replace it then.  PATTERN (A* | B) on a
				 * row where A is false and B is true: the A* branch's skip
				 * path runs straight to FIN, and that empty match must stand.
				 */
		alt_cur:
				if (cur.arg == RPR_ELEMIDX_INVALID)
				{
					nfa_state_dropped(winstate);
					next = false;
				}
				else
				{
					const RPRElemAct *sep = &acts[cur.arg];

					Assert(RPRElemIsSep(&winstate->rpPattern->elements[cur.arg]));
					fork = *st;
					nfa_state_created(winstate);
					/* arg2's eNext leads into the branch: the ALT, then a SEP */
					nfa_edge_move(&fork, &acts[cur.arg2].eNext);
					nfa_push(winstate, &sp, RPR_STEP_ALT, st, sep->jump,
							 cur.arg);
					cur.state = fork;
					cur.kind = RPR_STEP_ROUTE;
				}
				break;

			case RPR_OP_OPT:
			case RPR_OP_OPT_REL:

				/*
				 * A min-0 VAR routed to.  Entry-side check of the count-clear
				 * policy: a VAR is always routed to with a clean count.
				 */
				Assert(nfa_state_count(winstate, st) == 0);

				/* A repeated arrival would park a duplicate and redo the skip */
				if ((a->flags & RPR_AF_JOIN) && nfa_join_seen(winstate, st))
				{
					nfa_state_dropped(winstate);
					winstate->nfaStatesMerged++;
					next = false;
					break;
				}

				/*
				 * The skip leaves it at once.  When the skip lands directly
				 * on an outer END that iteration still ran, so
				 * nfa_state_exit_to() counts it.  A reluctant VAR prefers the
				 * skip; otherwise entering comes first.
				 */
				fork = *st;
				nfa_state_created(winstate);
				nfa_edge_exit(&fork, &a->eNext);
				if (op == RPR_OP_OPT_REL)
				{
					nfa_push(winstate, &sp, RPR_STEP_PARK, st, 0, 0);
					cur.state = fork;
					cur.kind = RPR_STEP_EXPAND;
				}
				else
				{
					nfa_push(winstate, &sp, RPR_STEP_EXPAND, &fork, 0, 0);
					goto park_cur;
				}
				break;

			case RPR_OP_FIN:
				nfa_add_matched_state(winstate, ctx, currentPos);
				next = false;
				break;

			case RPR_OP_ALT:
				if (nfa_control_cut(winstate, st, a))
				{
					next = false;
					break;
				}
				/* Expand the first branch now, skipping another pass */
				cur.kind = RPR_STEP_ALT;
				cur.arg = a->jump;
				cur.arg2 = st->elemIdx;
				goto alt_cur;

			case RPR_OP_BEGIN:
			case RPR_OP_BEGIN_SKIP:
			case RPR_OP_BEGIN_SKIP_REL:
				if (nfa_control_cut(winstate, st, a))
				{
					next = false;
					break;
				}

				/*
				 * BEGIN is only visited at initial group entry (loop-back
				 * goes straight to the first child), and the previous
				 * occupant of this level cleared the count on exit.
				 */
				Assert(nfa_state_count(winstate, st) == 0);

				cur.arg = st->elemIdx;
				if (op == RPR_OP_BEGIN)
				{
					cur.kind = RPR_STEP_ENTER;
					break;
				}

				/* The skip leaves through the END's exit */
				fork = *st;
				nfa_state_created(winstate);
				nfa_edge_exit(&fork, &a->eSkip);
				if (op == RPR_OP_BEGIN_SKIP_REL)
				{
					/* Reluctant: skip first, enter second */
					nfa_push(winstate, &sp, RPR_STEP_ENTER, st, cur.arg, 0);
					cur.state = fork;
					cur.kind = RPR_STEP_ROUTE;
				}
				else
				{
					nfa_push(winstate, &sp, RPR_STEP_ROUTE, &fork, 0, 0);
					cur.kind = RPR_STEP_ENTER;
				}
				break;

			case RPR_OP_END:
			case RPR_OP_END_REL:
				if (nfa_control_cut(winstate, st, a))
				{
					next = false;
					break;
				}
				count = nfa_act_count(a, st);
				if (count < a->min)
				{
					/* Below min the group loops back */
					nfa_edge_move(st, &a->eJump);
					cur.kind = RPR_STEP_ROUTE;
					break;
				}
				if (count >= a->loopMax)
				{
					/* Must exit: reached max iterations */
					nfa_edge_exit(st, &a->eNext);
					cur.kind = RPR_STEP_ROUTE;
					break;
				}
				goto end_both;

			case RPR_OP_END_LOOP:
			case RPR_OP_END_LOOP_REL:
				if (nfa_control_cut(winstate, st, a))
				{
					next = false;
					break;
				}
				Assert(nfa_state_count(winstate, st) >= a->min);
		end_both:
				/* Greedy loops first, reluctant exits first */
				fork = *st;
				nfa_state_created(winstate);
				nfa_edge_exit(&fork, &a->eNext);
				nfa_edge_move(st, &a->eJump);
				cur.kind = RPR_STEP_ROUTE;
				if (op == RPR_OP_END_REL || op == RPR_OP_END_LOOP_REL)
				{
					nfa_push(winstate, &sp, RPR_STEP_ROUTE, st, 0, 0);
					cur.state = fork;
				}
				else
					nfa_push(winstate, &sp, RPR_STEP_ROUTE, &fork, 0, 0);
				break;

			case RPR_OP_END_NULL_LOOP:
			case RPR_OP_END_NULL_LOOP_REL:
			case RPR_OP_END_NULL_EL:
			case RPR_OP_END_NULL_EL_REL:

				/*
				 * A nullable END whose cycle guard always lets the empty
				 * iteration leave: an unbounded group with min <= 1, whose
				 * count is at least min on arrival, or an EMPTY_LAST body.
				 * See RPR_OP_END_NULL for the guard.
				 */
				if (winstate->nfaVisitedEnds[WORDNUM(st->elemIdx)] &
					((bitmapword) 1 << BITNUM(st->elemIdx)))
				{
					nfa_edge_exit(st, &a->eNext);
					cur.kind = RPR_STEP_ROUTE;
					break;
				}
				if (nfa_control_cut(winstate, st, a))
				{
					next = false;
					break;
				}
				nfa_mark_visited(winstate, st->elemIdx);

				if (op == RPR_OP_END_NULL_EL || op == RPR_OP_END_NULL_EL_REL)
				{
					count = nfa_act_count(a, st);
					if (count < a->min)
					{
						/* Below min: loop; the guard exits the empty iteration */
						nfa_edge_move(st, &a->eJump);
						cur.kind = RPR_STEP_ROUTE;
						break;
					}
					if (count >= a->loopMax)
					{
						nfa_edge_exit(st, &a->eNext);
						cur.kind = RPR_STEP_ROUTE;
						break;
					}
				}
				else
					Assert(nfa_act_count(a, st) >= a->min);

				/* Loop and exit: greedy loops first, reluctant exits first */
				fork = *st;
				nfa_state_created(winstate);
				nfa_edge_exit(&fork, &a->eNext);
				nfa_edge_move(st, &a->eJump);
				cur.kind = RPR_STEP_ROUTE;
				if (op == RPR_OP_END_NULL_LOOP_REL || op == RPR_OP_END_NULL_EL_REL)
				{
					nfa_push(winstate, &sp, RPR_STEP_ROUTE, st, 0, 0);
					cur.state = fork;
				}
				else
					nfa_push(winstate, &sp, RPR_STEP_ROUTE, &fork, 0, 0);
				break;

			case RPR_OP_END_NULL:

				/*
				 * Cycle detection.  Only a nullable END is marked, so a set
				 * bit means the body just derived an empty match for this
				 * iteration: the DFS takes only epsilon transitions, so no
				 * row was consumed since the last visit.  At or above the
				 * lower bound an empty iteration stops the quantifier
				 * (SQL/RPR follows Perl here): leave the group at this rank
				 * rather than discarding the state, which would demote "leave
				 * the group" below the remaining alternatives.  Below the
				 * lower bound fall through to the must-loop path; each empty
				 * iteration's arrival increment advances the count toward
				 * min.
				 *
				 * When the body is RPR_ELEM_EMPTY_LAST, leaving below the
				 * lower bound too, with the remaining iterations taken as
				 * empty, is exact.  Any derivation that goes on past this
				 * empty iteration with consuming iterations maps the same
				 * rows as one that takes the consuming body's counterpart in
				 * its place and pads with empty iterations after, and that
				 * one ranks higher: at the first difference the counterpart
				 * beats the empty iteration.  The two succeed or fail
				 * together, so the loop-back can only park states for
				 * derivations that never win.  This keeps (A? B?){m,} from
				 * expanding once per count up to m.  The loop-back has to run
				 * otherwise: ((A? | B){4} C) over rows {B},{A},{A,C},{C}
				 * matches rows 1-3 by going empty twice and taking B only on
				 * the third iteration.
				 */
				if (winstate->nfaVisitedEnds[WORDNUM(st->elemIdx)] &
					((bitmapword) 1 << BITNUM(st->elemIdx)))
				{
					if (nfa_act_count(a, st) >= a->min ||
						(a->flags & RPR_AF_EMPTYLAST))
					{
						Assert(a->next != RPR_ELEMIDX_INVALID);
						nfa_edge_exit(st, &a->eNext);
						cur.kind = RPR_STEP_ROUTE;
						break;
					}
				}
				if (nfa_control_cut(winstate, st, a))
				{
					next = false;
					break;
				}
				nfa_mark_visited(winstate, st->elemIdx);

				count = nfa_act_count(a, st);
				if (count < a->min)
				{
					/*
					 * Below min the group only loops back.  Its empty
					 * iterations reach min and leave from there, ahead of
					 * any exit taken here.
					 */
					nfa_edge_move(st, &a->eJump);
					cur.kind = RPR_STEP_ROUTE;
				}
				else if (count >= a->loopMax)
				{
					nfa_edge_exit(st, &a->eNext);
					cur.kind = RPR_STEP_ROUTE;
				}
				else
				{
					fork = *st;
					nfa_state_created(winstate);
					nfa_edge_exit(&fork, &a->eNext);
					nfa_edge_move(st, &a->eJump);
					cur.kind = RPR_STEP_ROUTE;
					if (a->flags & RPR_AF_RELUCTANT)
					{
						nfa_push(winstate, &sp, RPR_STEP_ROUTE, st, 0, 0);
						cur.state = fork;
					}
					else
						nfa_push(winstate, &sp, RPR_STEP_ROUTE, &fork, 0, 0);
				}
				break;

			case RPR_OP_VAR:
			case RPR_OP_VAR_REL:

				/*
				 * A VAR source: it matched on this row, so decide whether it
				 * loops, exits, or both.
				 */
				count = nfa_act_count(a, st);
				Assert(count < a->loopMax || count >= a->min);
				if (count < a->min)
				{
					/*
					 * Below the minimum: matching this VAR again on the next
					 * row is the only legal continuation, so it stays parked
					 * where it is.
					 */
					goto park_cur;
				}
				if (count >= a->loopMax)
				{
					/* Exit only */
					nfa_edge_exit(st, &a->eNext);
					cur.kind = RPR_STEP_ROUTE;
					break;
				}
				goto var_both;

			case RPR_OP_VAR_LOOP:
			case RPR_OP_VAR_LOOP_REL:
				Assert(nfa_state_count(winstate, st) >= a->min);
		var_both:
				/* Greedy loops first, reluctant exits first */
				fork = *st;
				nfa_state_created(winstate);
				if (op == RPR_OP_VAR_REL || op == RPR_OP_VAR_LOOP_REL)
				{
					nfa_edge_exit(&fork, &a->eNext);
					nfa_push(winstate, &sp, RPR_STEP_PARK, st, 0, 0);
					cur.state = fork;
					cur.kind = RPR_STEP_ROUTE;
				}
				else
				{
					nfa_edge_exit(st, &a->eNext);
					nfa_push(winstate, &sp, RPR_STEP_ROUTE, st, 0, 0);
					cur.state = fork;
					goto park_cur;
				}
				break;

			default:
				elog(ERROR, "unrecognized RPR NFA op %d", op);
		}

		if (!next)
		{
			if (sp == 0)
				return;
			cur = winstate->nfaStack[--sp];
		}
	}
}

/*
 * nfa_step
 *
 * Take one step: expand every state, which has consumed the rows through
 * currentPos, through epsilon transitions, and match each VAR reached against
 * the next row with varMatched, keeping only the states that consume it.  A
 * FIN reached ends the match at currentPos; when states are kept,
 * nfa_fast_finish() may end it on the next row instead.  A new context's
 * initial state, numbered 0, has consumed nothing: it is routed rather than
 * expanded, so that a VAR there is matched, and its first step runs with
 * currentPos = startPos - 1, where an empty match ends.  varMatched NULL
 * makes every VAR fail, which drains the context at a frame or partition end.
 *
 * Processes the sources in order, each by a DFS that keeps lexical order.
 */
static void
nfa_step(WindowAggState *winstate, RPRNFAContext *ctx, RPRVarMatch *varMatched,
		 int64 currentPos)
{
	int			nsources = ctx->nstates;

	ctx->matchUpdated = false;
	ctx->lostToOlder = false;
	winstate->nfaBuildCount = 0;
	nfa_sets_begin(winstate, currentPos);

	for (int i = 0; i < nsources; i++)
	{
		RPRNFAStep	source;

		CHECK_FOR_INTERRUPTS();

		nfa_reset_visited(winstate);
		if (winstate->nfaHasJoin)
			nfa_set_clear(&winstate->nfaJoin, RPR_JOIN_MARKED);

		source.state = ctx->states[i];
		source.kind = source.state.stateNo == 0 ? RPR_STEP_ROUTE :
			RPR_STEP_EXPAND;
		nfa_expand(winstate, ctx, &source, varMatched, false, currentPos);

		/*
		 * Early termination: if a FIN was newly reached in this step, the
		 * remaining sources have worse lexical order and are dropped.
		 */
		if (ctx->matchUpdated)
		{
			winstate->nfaStatesActive -= nsources - i - 1;
			break;
		}
	}

	/* The kept states become the context's states */
	if (winstate->nfaBuildCount > ctx->maxstates)
	{
		int			newmax = Max(winstate->nfaBuildCount, 8);

		if (ctx->states == NULL)
			ctx->states = MemoryContextAlloc(winstate->partcontext,
											 sizeof(RPRNFAState) * newmax);
		else
			ctx->states = repalloc_array(ctx->states, RPRNFAState, newmax);
		ctx->maxstates = newmax;
	}
	if (winstate->nfaBuildCount > 0)
		memcpy(ctx->states, winstate->nfaBuild,
			   sizeof(RPRNFAState) * winstate->nfaBuildCount);
	ctx->nstates = winstate->nfaBuildCount;

	/*
	 * States kept: the first may still end the match on the next row, ahead
	 * of any FIN the step reached at a lower rank.
	 */
	if (ctx->nstates > 0)
	{
#ifndef USE_ASSERT_CHECKING
		/* Without RPR_ELEM_EXIT_MAY_FIN a VAR surely comes first */
		if (RPRElemExitMayFin(&winstate->rpPattern->elements[ctx->states[0].elemIdx]))
#endif
			nfa_fast_finish(winstate, ctx, currentPos + 1);
	}

	if (ctx->nstates == 0 && !ctx->matched)
		winstate->nfaMaybeDead = true;

	if (winstate->nfaHasDom)
		nfa_dom_register(winstate, ctx);
}

/*
 * nfa_first_path_reaches_var
 *
 * Whether the first path a step takes from head surely reaches a VAR before
 * FIN.  From head's VAR it follows exits into enclosing ENDs, each with its
 * iteration counted, and answers true at the first element that loops first
 * or lacks RPR_ELEM_EXIT_MAY_FIN.  An empty-loop END or a non-END exit
 * answers false.
 */
static bool
nfa_first_path_reaches_var(WindowAggState *winstate, RPRNFAState *head)
{
	RPRPatternElement *elements = winstate->rpPattern->elements;
	RPRNFAState st = *head;
	RPRPatternElement *elem = &elements[st.elemIdx];

	Assert(RPRElemIsVar(elem));

	for (;;)
	{
		int32		count = nfa_state_count(winstate, &st);
		int16		nextIdx;

		/* The exit reaches a VAR first, and so does the loop */
		if (!RPRElemExitMayFin(elem))
			return true;

		/* The loop comes first; a body that cannot match empty has a VAR */
		if (!RPRElemCanExit(elem, count) ||
			(!RPRElemIsReluctant(elem) && RPRElemCanLoop(elem, count)))
			return true;

		/* The exit enters the enclosing END, completing its iteration */
		nextIdx = elem->next;
		elem = &elements[nextIdx];
		if (!RPRElemIsEnd(elem) || RPRElemCanEmptyLoop(elem))
			return false;
		nfa_state_exit_to(winstate, &st, nextIdx);
	}
}

/*
 * nfa_fast_finish
 *
 * Finish ctx on endPos, the row its step has just consumed, when the first
 * path the next step would take from its first state reaches FIN before any
 * VAR.  A copy of that state is expanded with firstPathOnly, so the first VAR
 * reached ends the walk unevaluated.  The states after the first rank lower
 * and the step that reached FIN would drop them, so nothing is lost, and the
 * next row is not read for the match.  The walk is skipped when
 * nfa_first_path_reaches_var() shows that a VAR comes first.
 *
 * The walk starts with the context's sets cleared, so that nothing the step
 * reached cuts its path, and leaves the state counters as they were.
 */
static void
nfa_fast_finish(WindowAggState *winstate, RPRNFAContext *ctx, int64 endPos)
{
	bool		stepMatched = ctx->matchUpdated;
	bool		reachesVar = nfa_first_path_reaches_var(winstate,
														&ctx->states[0]);
	int64		statesTotal = winstate->nfaStatesTotalCreated;
	int64		statesMax = winstate->nfaStatesMax;
	int64		statesMerged = winstate->nfaStatesMerged;
	RPRNFAStep	first;

	/* Assert-enabled builds walk anyway, to check the answer */
#ifndef USE_ASSERT_CHECKING
	if (reachesVar)
		return;
#endif

	/* A match the step recorded ranks below the first state */
	ctx->matchUpdated = false;

	nfa_set_clear(&winstate->nfaSeen, RPR_SEEN_CTX);
	if (winstate->nfaHasJoin)
	{
		nfa_set_clear(&winstate->nfaJoin, RPR_JOIN_UNMARKED);
		nfa_set_clear(&winstate->nfaJoin, RPR_JOIN_MARKED);
	}
	nfa_reset_visited(winstate);

	first.state = ctx->states[0];
	first.kind = RPR_STEP_EXPAND;
	nfa_state_created(winstate);
	nfa_expand(winstate, ctx, &first, NULL, true, endPos);

	/* The walk's states are not counted */
	winstate->nfaStatesTotalCreated = statesTotal;
	winstate->nfaStatesMax = statesMax;
	winstate->nfaStatesMerged = statesMerged;

	/* A VAR came first: nothing was recorded */
	if (!ctx->matched || ctx->matchEndRow != endPos)
	{
		ctx->matchUpdated = stepMatched;
		return;
	}
	Assert(!reachesVar);

	nfa_drop_states(winstate, ctx);
}

/*
 * nfa_invalidate_dependent_vars
 *		Invalidate match_start-dependent DEFINE variables for a context whose
 *		matchStartRow differs from the shared evaluation's nav_match_start.
 *
 * Only variables in defineMatchStartDependent are affected: they are reset to
 * RPR_VAR_UNEVALUATED so nfa_step() re-evaluates them lazily against this
 * context's matchStartRow.  The remaining variables keep their cached value
 * across contexts, since they do not read nav_match_start.
 *
 * nav_match_start is installed for this context and left in place: FIRST/LAST
 * read it at evaluation time, which happens later during nfa_step(), so it
 * must NOT be restored here.  The next context's invalidation, or the next
 * row's shared setup in advance_reduced_frame_nfa, overwrites it.
 */
static void
nfa_invalidate_dependent_vars(WindowAggState *winstate, RPRNFAContext *ctx,
							  int64 currentPos)
{
	int			varIdx = -1;

	if (bms_is_empty(winstate->defineMatchStartDependent) ||
		ctx->matchStartRow == winstate->nav_match_start)
		return;

	/* Caller keeps winstate->currentpos at the scan position for lazy eval. */
	Assert(winstate->currentpos == currentPos);

	/* Install this context's match_start for FIRST/LAST and keep it in place. */
	winstate->nav_match_start = ctx->matchStartRow;

	/* Invalidate nav_slot cache since match_start changed */
	winstate->nav_slot_pos = -1;

	/* Reset only the dependent variables so they re-evaluate lazily. */
	while ((varIdx = bms_next_member(winstate->defineMatchStartDependent,
									 varIdx)) >= 0)
		winstate->nfaVarMatched[varIdx] = RPR_VAR_UNEVALUATED;
}


/***********************************************************************
 * API exposed to nodeWindowAgg.c
 ***********************************************************************/

/* Work out the move from src to dst once; see nfa_state_move() */
static void
nfa_edge_init(WindowAggState *winstate, RPRElemEdge *edge, int src, int dst)
{
	RPRPatternElement *elements = winstate->rpPattern->elements;

	memset(edge, 0, sizeof(RPRElemEdge));
	edge->kind = RPR_EDGE_NONE;
	if (dst < 0 || dst >= winstate->rpPattern->numElements)
		return;
	edge->srcBase = winstate->nfaNumbering[src].base;
	edge->dstBase = winstate->nfaNumbering[dst].base;
	edge->dstRadix = winstate->nfaNumbering[dst].radix.d;
	edge->srcDiv = &winstate->nfaNumbering[src].radix;
	edge->dstDiv = &winstate->nfaNumbering[dst].radix;
	edge->dst = (int16) dst;
	if (elements[dst].depth == elements[src].depth + 1)
		edge->kind = RPR_EDGE_IN;
	else if (elements[dst].depth == elements[src].depth)
		edge->kind = RPR_EDGE_SAME;
	else
	{
		Assert(elements[dst].depth + 1 == elements[src].depth &&
			   RPRElemIsEnd(&elements[dst]));
		edge->kind = RPR_EDGE_OUT;
	}
	edge->toEnd = RPRElemIsEnd(&elements[dst]);
	edge->clamp = !RPRElemIsUnbounded(&elements[dst]) ? PG_INT32_MAX :
		Max(elements[dst].min, 1);
}

/*
 * ExecRPRInitStates
 *
 * Set up state numbering for the pattern: each element's first state number,
 * and the two sets that detect states already reached.
 */
void
ExecRPRInitStates(WindowAggState *winstate)
{
	RPRPattern *pattern = winstate->rpPattern;
	int64	   *bases;

	Assert(pattern->numStates > 0);

	bases = palloc_array(int64, pattern->numElements);
	(void) RPRStateBases(pattern, bases);
	winstate->nfaNumbering = palloc0_array(RPRElemNumbering,
										   pattern->numElements);
	for (int i = 0; i < pattern->numElements; i++)
	{
		RPRElemNumbering *num = &winstate->nfaNumbering[i];

		num->base = bases[i];
		nfa_divisor_init(&num->radix, RPRElemRadix(&pattern->elements[i]));
	}
	pfree(bases);

	winstate->nfaActs = palloc0_array(RPRElemAct, pattern->numElements);
	for (int i = 0; i < pattern->numElements; i++)
	{
		RPRPatternElement *e = &pattern->elements[i];
		RPRElemAct *act = &winstate->nfaActs[i];
		bool		rel = RPRElemIsReluctant(e);
		bool		always = RPRElemIsUnbounded(e) && e->min <= 1;
		uint8		x = PG_UINT8_MAX;	/* SEP: never a state's element */

		if (RPRElemIsVar(e))
		{
			/* a VAR is expanded with count 0 too, so only min 0 is always */
			x = (always && e->min == 0) ?
				(rel ? RPR_OP_VAR_LOOP_REL : RPR_OP_VAR_LOOP) :
				(rel ? RPR_OP_VAR_REL : RPR_OP_VAR);
			act->ops[RPR_STEP_ROUTE] = !RPRElemCanSkip(e) ? RPR_STEP_PARK :
				(rel ? RPR_OP_OPT_REL : RPR_OP_OPT);
		}
		else
		{
			if (RPRElemIsFin(e))
				x = RPR_OP_FIN;
			else if (RPRElemIsAlt(e))
				x = RPR_OP_ALT;
			else if (RPRElemIsBegin(e))
				x = !RPRElemCanSkip(e) ? RPR_OP_BEGIN :
					(rel ? RPR_OP_BEGIN_SKIP_REL : RPR_OP_BEGIN_SKIP);
			else if (RPRElemIsEnd(e))
				x = RPRElemCanEmptyLoop(e) ?
					(always ? (rel ? RPR_OP_END_NULL_LOOP_REL : RPR_OP_END_NULL_LOOP) :
					 RPRElemIsEmptyLast(e) ?
					 (rel ? RPR_OP_END_NULL_EL_REL : RPR_OP_END_NULL_EL) :
					 RPR_OP_END_NULL) :
					always ? (rel ? RPR_OP_END_LOOP_REL : RPR_OP_END_LOOP) :
					(rel ? RPR_OP_END_REL : RPR_OP_END);
			act->ops[RPR_STEP_ROUTE] = x;	/* a control element expands */
		}
		act->ops[RPR_STEP_EXPAND] = x;
		act->flags = (RPRElemIsJoin(e) ? RPR_AF_JOIN : 0) |
			(rel ? RPR_AF_RELUCTANT : 0) |
			(RPRElemIsEmptyLast(e) ? RPR_AF_EMPTYLAST : 0);
		act->next = e->next;
		act->jump = e->jump;
		act->skip = RPRElemIsBegin(e) ? pattern->elements[e->jump].next :
			RPR_ELEMIDX_INVALID;
		act->min = e->min;
		act->loopMax = RPRElemIsUnbounded(e) ? PG_INT32_MAX : e->max;
		act->base = winstate->nfaNumbering[i].base;
		act->div = &winstate->nfaNumbering[i].radix;
		act->countMask = (act->div->d & (act->div->d - 1)) == 0 ?
			act->div->d - 1 : -1;
		act->varId = RPRElemIsVar(e) ? e->varId : 0;
		act->incClamp = !RPRElemIsUnbounded(e) ? PG_INT32_MAX :
			Max(e->min, 1);
	}

	/* Edges; a SEP's next edge starts from its ALT, where the state sits */
	{
		int16	   *from = palloc_array(int16, pattern->numElements);

		for (int i = 0; i < pattern->numElements; i++)
			from[i] = i;
		for (int i = 0; i < pattern->numElements; i++)
			if (RPRElemIsAlt(&pattern->elements[i]))
				for (RPRElemIdx s = pattern->elements[i].jump;
					 s != RPR_ELEMIDX_INVALID; s = pattern->elements[s].jump)
					from[s] = i;
		for (int i = 0; i < pattern->numElements; i++)
		{
			RPRPatternElement *e = &pattern->elements[i];
			RPRElemAct *act = &winstate->nfaActs[i];

			nfa_edge_init(winstate, &act->eNext, from[i], e->next);
			if (RPRElemIsEnd(e))
				nfa_edge_init(winstate, &act->eJump, i, e->jump);
			if (RPRElemIsBegin(e))
				nfa_edge_init(winstate, &act->eSkip, i, act->skip);
		}
		pfree(from);
	}
	winstate->nfaHasDom = pattern->isMergeable && nfa_dom_init(winstate);

	/* The step way is used only when the pattern is mergeable */
	nfa_set_init(&winstate->nfaSeen, pattern->numStates,
				 RPR_SET_LEAF_STATES, pattern->isMergeable ? 2 : 1);
	winstate->nfaNumDefine = list_length(winstate->defineClauseExprs);
	if (winstate->nfaHasDom)
		nfa_set_init(&winstate->nfaDomBest, pattern->numStates,
					 RPR_MAP_LEAF_KEYS, 1);
	winstate->nfaStepRow = PG_INT64_MIN;

	/*
	 * The join memo keys a state number with a count of marked nullable ENDs;
	 * when that does not fit int64, only unmarked arrivals are recorded.
	 */
	winstate->nfaHasJoin = false;
	winstate->nfaJoinRadix = 1;
	{
		int64		nullableEnds = 0;
		int64		numKeys;

		for (int i = 0; i < pattern->numElements; i++)
		{
			RPRPatternElement *elem = &pattern->elements[i];

			if (RPRElemIsJoin(elem))
				winstate->nfaHasJoin = true;
			if (RPRElemIsEnd(elem) && RPRElemCanEmptyLoop(elem))
				nullableEnds++;
		}
		if (winstate->nfaHasJoin)
		{
			if (!pg_mul_s64_overflow(pattern->numStates, nullableEnds + 1,
									 &numKeys))
				winstate->nfaJoinRadix = nullableEnds + 1;
			else
				numKeys = pattern->numStates;
			nfa_set_init(&winstate->nfaJoin, numKeys, RPR_SET_LEAF_STATES, 2);
		}
	}
	winstate->nfaVisitedCount = 0;

	winstate->nfaBuildMax = 64;
	winstate->nfaBuild = palloc_array(RPRNFAState, winstate->nfaBuildMax);
	winstate->nfaBuildCount = 0;
	winstate->nfaStackMax = 64;
	winstate->nfaStack = palloc_array(RPRNFAStep, winstate->nfaStackMax);
}

/*
 * ExecRPRStartContext
 *
 * Start a new match context at given position, holding the initial state,
 * and add it to the tail of winstate->nfaContext list.
 */
RPRNFAContext *
ExecRPRStartContext(WindowAggState *winstate, int64 startPos)
{
	RPRNFAContext *ctx;

	ctx = nfa_context_make(winstate);
	ctx->matchStartRow = startPos;

	/* The initial state: element 0 with every count at zero, numbered 0 */
	if (ctx->maxstates == 0)
	{
		ctx->maxstates = 8;
		ctx->states = MemoryContextAlloc(winstate->partcontext,
										 sizeof(RPRNFAState) * ctx->maxstates);
	}
	ctx->states[0].elemIdx = 0;
	ctx->states[0].stateNo = 0;
	ctx->nstates = 1;
	nfa_state_created(winstate);

	/*
	 * Add to tail of active context list (doubly-linked, oldest-first).
	 * matchStartRow increases along the list, so the head holds the smallest
	 * -- an ordering other code relies on.  At most one context starts at a
	 * row: the on-demand path in update_reduced_frame creates one only where
	 * none exists.
	 */
	Assert(winstate->nfaContextTail == NULL ||
		   startPos > winstate->nfaContextTail->matchStartRow);
	ctx->prev = winstate->nfaContextTail;
	ctx->next = NULL;
	if (winstate->nfaContextTail != NULL)
		winstate->nfaContextTail->next = ctx;
	else
		winstate->nfaContext = ctx; /* first context becomes head */
	winstate->nfaContextTail = ctx;

	/*
	 * The initial state is left unexpanded: the first ExecRPRProcessRow() for
	 * startPos steps it, or ExecRPRFinalizeAllContexts() when the partition
	 * ends first.  An empty match ends at startPos - 1.
	 */
	return ctx;
}

/*
 * ExecRPRFreeContext
 *
 * Unlink context from active list and return it to free list.
 * Also frees any states in the context.
 */
void
ExecRPRFreeContext(WindowAggState *winstate, RPRNFAContext *ctx)
{
	/* Unlink from active list first */
	nfa_unlink_context(winstate, ctx);

	/* Update statistics */
	winstate->nfaContextsActive--;

	/*
	 * Its states may stand in the current set for a newer context to merge
	 * into; once they are gone, the set must be built afresh.
	 */
	if (ctx->nstates > 0)
	{
		nfa_drop_states(winstate, ctx);
		winstate->nfaStepRow = PG_INT64_MIN;
	}
	if (ctx->matched)
		nfa_state_dropped(winstate);

	/* The states array stays with the context for its next use */
	ctx->next = winstate->nfaContextFree;
	ctx->nstates = 0;
	ctx->matchStartRow = -1;
	ctx->matchEndRow = -1;
	ctx->lastProcessedRow = -1;
	ctx->matched = false;
	ctx->matchUpdated = false;
	ctx->lostToOlder = false;
	winstate->nfaContextFree = ctx;
}

/*
 * ExecRPRRecordContextSuccess
 *
 * Record a successful context in statistics.
 */
void
ExecRPRRecordContextSuccess(WindowAggState *winstate, int64 matchLen)
{
	winstate->nfaMatchesSucceeded++;
	nfa_update_length_stats(winstate->nfaMatchesSucceeded,
							&winstate->nfaMatchLen,
							matchLen);
}

/*
 * ExecRPRRecordContextFailure
 *
 * Record a failed context in statistics.
 * If failedLen == 1, count as pruned (failed on first row).
 * If failedLen > 1, count as mismatched and update length stats.
 */
void
ExecRPRRecordContextFailure(WindowAggState *winstate, int64 failedLen)
{
	if (failedLen == 1)
	{
		winstate->nfaContextsPruned++;
	}
	else
	{
		winstate->nfaMatchesFailed++;
		nfa_update_length_stats(winstate->nfaMatchesFailed,
								&winstate->nfaFailLen,
								failedLen);
	}
}

/*
 * ExecRPRProcessRow
 *
 * Step every context on one row, oldest first: expand the states that
 * consumed the previous row and keep those whose VAR this row matches.  A
 * FIN reached ends the match at the previous row, a fast finish on this one.
 * When the pattern is mergeable, a context drops the states an older context
 * already holds or dominates, and one left with nothing is freed.
 */
void
ExecRPRProcessRow(WindowAggState *winstate, int64 currentPos)
{
	RPRVarMatch *varMatched = winstate->nfaVarMatched;
	int64		frameOffset = -1;	/* -1 = frame runs to the partition end */

	/*
	 * Check if we have a limited frame (ROWS ... N FOLLOWING). Each context
	 * needs its own frame end based on matchStartRow + offset.
	 */
	if (!(winstate->frameOptions & FRAMEOPTION_END_UNBOUNDED_FOLLOWING))
		frameOffset = DatumGetInt64(winstate->endOffsetValue);

	/* Allow query cancellation once per row for simple/low-state patterns */
	CHECK_FOR_INTERRUPTS();

	for (RPRNFAContext *ctx = winstate->nfaContext, *next; ctx != NULL; ctx = next)
	{
		if (ctx->nstates == 0)
		{
			next = ctx->next;
			continue;
		}

		/* Check frame boundary - finalize the context when it is reached */
		if (frameOffset >= 0)
		{
			int64		ctxFrameEnd;

			/*
			 * Clamp to PG_INT64_MAX on overflow.  frameOffset can be as large
			 * as PG_INT64_MAX (e.g. "ROWS <huge> FOLLOWING"), so add the
			 * offset and the trailing +1 in two separately checked steps to
			 * avoid signed-integer overflow in the "frameOffset + 1"
			 * subexpression.
			 */
			if (pg_add_s64_overflow(ctx->matchStartRow, frameOffset,
									&ctxFrameEnd) ||
				pg_add_s64_overflow(ctxFrameEnd, 1, &ctxFrameEnd))
				ctxFrameEnd = PG_INT64_MAX;

			/*
			 * currentPos advances by exactly one per call, and a finalized
			 * context is skipped by the nstates == 0 guard above, so it can
			 * only ever reach ctxFrameEnd, never overshoot it.  The Assert
			 * turns a future change that broke that invariant into an
			 * immediate failure rather than a silent slip past the boundary.
			 */
			Assert(currentPos <= ctxFrameEnd);

			if (currentPos == ctxFrameEnd)
			{
				/* Frame boundary reached: no row is left to consume */
				nfa_step(winstate, ctx, NULL, currentPos - 1);
				Assert(ctx->nstates == 0);

				if (ctx->matchUpdated && winstate->rpSkipTo == ST_PAST_LAST_ROW)
					nfa_prune_skipped_contexts(winstate, ctx);
				next = ctx->next;
				continue;
			}
		}

		/*
		 * If this context has a different matchStartRow than the one used in
		 * the shared evaluation, invalidate its match_start-dependent
		 * variables so nfa_step() re-evaluates them lazily with this
		 * context's matchStartRow.
		 *
		 * The head context carries no explicit invalidation: it relies on the
		 * ambient nav_match_start installed by advance_reduced_frame_nfa, so
		 * it must be reached before any other context overwrites
		 * nav_match_start.
		 */
		Assert(ctx != winstate->nfaContext ||
			   ctx->matchStartRow == winstate->nav_match_start);

		nfa_invalidate_dependent_vars(winstate, ctx, currentPos);

		nfa_step(winstate, ctx, varMatched, currentPos - 1);
		ctx->lastProcessedRow = currentPos;

		if (ctx->matchUpdated && winstate->rpSkipTo == ST_PAST_LAST_ROW)
			nfa_prune_skipped_contexts(winstate, ctx);

		next = ctx->next;

		/*
		 * A context whose states all went to older contexts, with no match of
		 * its own, has nothing left that an older context will not decide.
		 */
		if (ctx->nstates == 0 && !ctx->matched && ctx->lostToOlder)
		{
			Assert(ctx != winstate->nfaContext);
			ExecRPRFreeContext(winstate, ctx);
			winstate->nfaContextsMerged++;
		}
	}
}

/*
 * ExecRPRCleanupDeadContexts
 *
 * Remove contexts that have failed (no active states and no match).
 * These are contexts that failed during normal processing and should be
 * counted as pruned (if length 1) or mismatched (if length > 1).  Returns
 * at once unless nfaMaybeDead says one may have died since the last call.
 */
void
ExecRPRCleanupDeadContexts(WindowAggState *winstate, RPRNFAContext *excludeCtx)
{
	RPRNFAContext *ctx;
	RPRNFAContext *next;

	/* Nothing has died since the last walk */
	if (!winstate->nfaMaybeDead)
		return;
	winstate->nfaMaybeDead = false;

	for (ctx = winstate->nfaContext; ctx != NULL; ctx = next)
	{
		CHECK_FOR_INTERRUPTS();

		next = ctx->next;

		/* Skip contexts still processing */
		if (ctx->nstates > 0)
			continue;

		/* Skip the target context, to be looked at again next time */
		if (ctx == excludeCtx)
		{
			if (!ctx->matched)
				winstate->nfaMaybeDead = true;
			continue;
		}

		/*
		 * Skip contexts that recorded a match (handled by SKIP logic).  Test
		 * matched, not matchEndRow: an empty match ends at matchStartRow - 1,
		 * so a row-length test would take it for a failure and count it as
		 * pruned or mismatched.
		 */
		if (ctx->matched)
			continue;

		/*
		 * Failed context: always removed below.  Only record the failure
		 * statistic if it actually processed its start row; contexts created
		 * for beyond-partition rows are removed without being counted.
		 */
		if (ctx->lastProcessedRow >= ctx->matchStartRow)
		{
			ExecRPRRecordContextFailure(winstate,
										ctx->lastProcessedRow - ctx->matchStartRow + 1);
		}

		ExecRPRFreeContext(winstate, ctx);
	}
}

/*
 * ExecRPRFinalizeAllContexts
 *
 * Partition-end classification policy: kill any VAR states still pursuing
 * when rows run out, so cleanup sees a uniform ctx->nstates == 0 across
 * every context.  By the time this runs, all genuine FIN reaches have
 * already been recorded in-flight; three shapes survive here:
 *
 *   - Pure pursuit (matched false): VAR states waiting for input
 *     that never arrives (e.g., A+ B mid-pattern at partition end).
 *   - Empty-match candidate + pursuit (matched,
 *     matchEndRow < matchStartRow): a first-step FIN via skips recorded
 *     an empty match while VAR states are still chasing a longer one
 *     (e.g., greedy A*).
 *   - Real match + pursuit (matched,
 *     matchEndRow >= matchStartRow): a match has been recorded and VAR
 *     states are still looping for a longer one.
 *
 * Killing the VAR reclassifies pure pursuit as a failure in cleanup
 * (otherwise it lingers without contributing to stats).  The other two both
 * carry a recorded match, so cleanup skips them: an empty match is a
 * length-0 success, not a failure, and update_reduced_frame registers it as
 * such through its head-context path.  They still go through the same
 * uniform path so partition-end classification stays centralized.
 *
 * Implementation: a step with varMatched NULL makes every VAR fail and
 * drains the remaining epsilon transitions.
 */
void
ExecRPRFinalizeAllContexts(WindowAggState *winstate, int64 lastPos)
{
	RPRNFAContext *ctx;

	for (ctx = winstate->nfaContext; ctx != NULL; ctx = ctx->next)
	{
		CHECK_FOR_INTERRUPTS();

		if (ctx->nstates > 0)
		{
			nfa_step(winstate, ctx, NULL, lastPos);
			Assert(ctx->nstates == 0);

			if (ctx->matchUpdated && winstate->rpSkipTo == ST_PAST_LAST_ROW)
				nfa_prune_skipped_contexts(winstate, ctx);
		}
	}
}
