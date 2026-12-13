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
 */
static inline void
nfa_mark_visited(WindowAggState *winstate, int16 elemIdx)
{
	int16		w = WORDNUM(elemIdx);

	winstate->nfaVisitedEnds[w] |= ((bitmapword) 1 << BITNUM(elemIdx));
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

/* Forward declarations */
static RPRNFAState *nfa_state_make(WindowAggState *winstate);
static void nfa_state_free(WindowAggState *winstate, RPRNFAState *state);
static void nfa_state_free_list(WindowAggState *winstate, RPRNFAState *list);
static RPRNFAState *nfa_state_clone(WindowAggState *winstate,
									RPRNFAState *src);
static int32 nfa_state_count(WindowAggState *winstate, RPRNFAState *state);
static void nfa_state_set_count(WindowAggState *winstate, RPRNFAState *state,
								int32 count);
static void nfa_state_move(WindowAggState *winstate, RPRNFAState *state,
						   int16 targetIdx);
static void nfa_set_init(RPRStateSet *set, int64 numKeys, int leafKeys,
						 int ways);
static void nfa_set_clear(RPRStateSet *set, int way);
static void nfa_sets_begin(WindowAggState *winstate, int64 currentPos);
static void nfa_append_state_unique(WindowAggState *winstate,
									RPRNFAContext *ctx, RPRNFAState *state,
									RPRVarMatch *varMatched,
									bool firstPathOnly);
static void nfa_add_matched_state(WindowAggState *winstate, RPRNFAContext *ctx,
								  RPRNFAState *state, int64 matchEndRow);

static RPRNFAContext *nfa_context_make(WindowAggState *winstate);
static void nfa_unlink_context(WindowAggState *winstate, RPRNFAContext *ctx);

static void nfa_update_length_stats(int64 count, NFALengthStats *stats, int64 newLen);
static void nfa_record_context_skipped(WindowAggState *winstate, int64 skippedLen);

static void nfa_prune_skipped_contexts(WindowAggState *winstate,
									   RPRNFAContext *ctx);

static inline bool nfa_eval_var_match(WindowAggState *winstate,
									  RPRPatternElement *elem,
									  RPRVarMatch *varMatched);
static void nfa_route_to_elem(WindowAggState *winstate, RPRNFAContext *ctx,
							  RPRNFAState *state,
							  RPRPatternElement *targetElem, RPRVarMatch *varMatched, bool firstPathOnly,
							  int64 currentPos);
static void nfa_advance_alt(WindowAggState *winstate, RPRNFAContext *ctx,
							RPRNFAState *state, RPRPatternElement *elem,
							RPRVarMatch *varMatched, bool firstPathOnly,
							int64 currentPos);
static void nfa_advance_begin(WindowAggState *winstate, RPRNFAContext *ctx,
							  RPRNFAState *state, RPRPatternElement *elem,
							  RPRVarMatch *varMatched, bool firstPathOnly,
							  int64 currentPos);
static void nfa_advance_end(WindowAggState *winstate, RPRNFAContext *ctx,
							RPRNFAState *state, RPRPatternElement *elem,
							RPRVarMatch *varMatched, bool firstPathOnly,
							int64 currentPos);
static void nfa_advance_var(WindowAggState *winstate, RPRNFAContext *ctx,
							RPRNFAState *state, RPRPatternElement *elem,
							RPRVarMatch *varMatched, bool firstPathOnly,
							int64 currentPos);
static void nfa_advance_state(WindowAggState *winstate, RPRNFAContext *ctx,
							  RPRNFAState *state, RPRVarMatch *varMatched, bool firstPathOnly,
							  int64 currentPos);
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
 */

/*
 * nfa_state_make
 *
 * Allocate an NFA state, reusing from freeList if available.
 * freeList is stored in WindowAggState for reuse across match attempts.
 */
static RPRNFAState *
nfa_state_make(WindowAggState *winstate)
{
	RPRNFAState *state;

	/* Try to reuse from free list first */
	if (winstate->nfaStateFree != NULL)
	{
		state = winstate->nfaStateFree;
		winstate->nfaStateFree = state->next;
	}
	else
	{
		/* Allocate in partition context for proper lifetime */
		state = MemoryContextAlloc(winstate->partcontext, sizeof(RPRNFAState));
	}

	/* Zero is element 0 with every count at zero, since its base is 0 */
	memset(state, 0, sizeof(RPRNFAState));

	/* Update statistics */
	winstate->nfaStatesActive++;
	winstate->nfaStatesTotalCreated++;
	winstate->nfaStatesMax = Max(winstate->nfaStatesMax,
								 winstate->nfaStatesActive);

	return state;
}

/*
 * nfa_state_free
 *
 * Return a state to the free list for later reuse.
 */
static void
nfa_state_free(WindowAggState *winstate, RPRNFAState *state)
{
	winstate->nfaStatesActive--;
#ifdef USE_VALGRIND
	/* real free so Valgrind catches use-after-free instead of recycling */
	pfree(state);
#else
	state->next = winstate->nfaStateFree;
	winstate->nfaStateFree = state;
#endif
}

/*
 * nfa_state_free_list
 *
 * Return all states in a list to the free list.
 */
static void
nfa_state_free_list(WindowAggState *winstate, RPRNFAState *list)
{
	RPRNFAState *next;

	for (; list != NULL; list = next)
	{
		next = list->next;
		nfa_state_free(winstate, list);
	}
}

/*
 * nfa_state_clone
 *
 * Copy src: same element, same counts.  Callers move the copy from there.
 *
 * Caller is responsible for linking the returned state.
 */
static RPRNFAState *
nfa_state_clone(WindowAggState *winstate, RPRNFAState *src)
{
	RPRNFAState *state = nfa_state_make(winstate);

	state->elemIdx = src->elemIdx;
	state->stateNo = src->stateNo;

	return state;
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
 *   entry by nfa_advance_begin/nfa_route_to_elem).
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
#define RPR_SEEN_CTX		0	/* reached by the advancing context */
#define RPR_SEEN_STEP		1	/* parked on this row by any context */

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
	for (RPRNFAState *st = ctx->states; st != NULL; st = st->next)
	{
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
 * nfa_sets_begin
 *
 * Start the sets for the context about to advance.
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
 * nfa_append_state_unique
 *
 * The step has reached a VAR: match it against the current row, and keep the
 * state that consumes the row at the end of the ctx->states list, unless one
 * equal to it is already kept.  Earlier states have better lexical order (DFS
 * order), so the kept one wins and the new one is freed.  Equal states are
 * compared after consuming, when both have read the same rows.
 */
static void
nfa_append_state_unique(WindowAggState *winstate, RPRNFAContext *ctx,
						RPRNFAState *state, RPRVarMatch *varMatched,
						bool firstPathOnly)
{
	RPRPatternElement *elem = &winstate->rpPattern->elements[state->elemIdx];
	RPRSetLeaf **entry;
	bool		duplicate = false;
	bool		dominated = false;
	int32		count;

	Assert(RPRElemIsVar(elem));

	/*
	 * The walk of nfa_fast_finish() stops at the first VAR, unevaluated;
	 * matchUpdated cuts every path after this one.
	 */
	if (firstPathOnly)
	{
		nfa_state_free(winstate, state);
		ctx->matchUpdated = true;
		return;
	}

	/*
	 * Nothing is kept once this step has recorded: a state kept here survives
	 * to the next row, where it could complete and replace the match that
	 * outranks it.
	 */
	Assert(!ctx->matchUpdated);

	if (!nfa_eval_var_match(winstate, elem, varMatched))
	{
		nfa_state_free(winstate, state);
		return;
	}

	/*
	 * Consume the row.  An unbounded VAR's count stops at Max(min, 1), past
	 * which the value no longer matters; see "State sets".
	 */
	count = nfa_state_count(winstate, state);
	RPRCountIncrement(elem, count);
	Assert(RPRElemWithinMax(elem, count));
	nfa_state_set_count(winstate, state, count);

	/*
	 * A state this context reached first outranks this one, and so does one
	 * an older context kept on this row, equal or dominating.  A state found
	 * only in the step set is one of the latter.
	 */
	entry = nfa_set_entry(&winstate->nfaSeen, state->stateNo, true);
	if (nfa_leaf_test_and_set(nfa_set_way_leaf(&winstate->nfaSeen, entry,
											   RPR_SEEN_CTX, true),
							  state->stateNo))
		duplicate = true;
	else if (winstate->rpPattern->isMergeable)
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
		/* The existing state has better lexical order; discard the new one */
		nfa_state_free(winstate, state);
		if (dominated)
			winstate->nfaStatesDominated++;
		else
			winstate->nfaStatesMerged++;
		return;
	}

	/* No duplicate, add at end */
	state->next = NULL;
	if (winstate->nfaAppendTail == NULL)
		ctx->states = state;
	else
		winstate->nfaAppendTail->next = state;
	winstate->nfaAppendTail = state;
}

/*
 * nfa_add_matched_state
 *
 * Record a state that reached FIN, replacing any previous match.
 */
static void
nfa_add_matched_state(WindowAggState *winstate, RPRNFAContext *ctx,
					  RPRNFAState *state, int64 matchEndRow)
{
	/*
	 * One step records at most one match.  The guards below stop every
	 * less-preferred path once matchUpdated is set, so arriving here twice
	 * would mean a path that can reach FIN is not reading it.
	 */
	Assert(!ctx->matchUpdated);

	if (ctx->matchedState != NULL)
		nfa_state_free(winstate, ctx->matchedState);

	ctx->matchedState = state;
	state->next = NULL;
	ctx->matchEndRow = matchEndRow;

	/*
	 * Tell the frames that are unwinding.  FIN is not marked visited, so an
	 * expansion can reach it more than once, and the later arrival is the
	 * less preferred one: the paths that cut less-preferred alternatives read
	 * this and stop rather than record again.
	 */
	ctx->matchUpdated = true;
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
		ctx = winstate->nfaContextFree;
		winstate->nfaContextFree = ctx->next;
	}
	else
	{
		/* Allocate in partition context for proper lifetime */
		ctx = MemoryContextAlloc(winstate->partcontext, sizeof(RPRNFAContext));
	}

	ctx->next = NULL;
	ctx->prev = NULL;
	ctx->states = NULL;
	ctx->matchStartRow = -1;
	ctx->matchEndRow = -1;
	ctx->lastProcessedRow = -1;
	ctx->matchedState = NULL;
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
		if (nextCtx->states != NULL)
			lastRow = Max(lastRow, matchEndRow);
		Assert(lastRow >= nextCtx->matchStartRow);

		skippedLen = lastRow - nextCtx->matchStartRow + 1;
		nfa_record_context_skipped(winstate, skippedLen);

		ExecRPRFreeContext(winstate, nextCtx);
	}
}

/*
 * nfa_eval_var_match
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
nfa_eval_var_match(WindowAggState *winstate, RPRPatternElement *elem,
				   RPRVarMatch *varMatched)
{
	int			varId;

	/* This function should only be called for VAR elements */
	Assert(RPRElemIsVar(elem));

	if (varMatched == NULL)
		return false;

	varId = elem->varId;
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
 * nfa_route_to_elem
 *
 * Route state to the target element. If VAR, add to ctx->states and process
 * skip path if optional. Otherwise, continue epsilon expansion via recursion.
 */
static void
nfa_route_to_elem(WindowAggState *winstate, RPRNFAContext *ctx,
				  RPRNFAState *state, RPRPatternElement *targetElem,
				  RPRVarMatch *varMatched, bool firstPathOnly,
				  int64 currentPos)
{
	if (RPRElemIsVar(targetElem))
	{
		RPRNFAState *skipState = NULL;

		/*
		 * Entry-side check of the count-clear policy: a VAR is always routed
		 * to with a clean slot.  Each element zeroes its own count on exit,
		 * so a nonzero count here would be a leak from an earlier element
		 * (see nfa_advance_var / nfa_advance_end exit handling).
		 */
		Assert(state->elemIdx == targetElem - winstate->rpPattern->elements);
		Assert(nfa_state_count(winstate, state) == 0);

		/* Create skip state before add_unique, which may free state */
		if (RPRElemCanSkip(targetElem))
		{
			skipState = nfa_state_clone(winstate, state);

			/*
			 * When the skip lands directly on an outer END, increment its
			 * iteration count, just as the exit path in nfa_advance_var does:
			 * a skipped iteration still ran, and that count is what the
			 * group's min check and the cycle guard's below-min fall-through
			 * both read.
			 */
			nfa_state_exit_to(winstate, skipState, targetElem->next);
		}

		if (skipState != NULL && RPRElemIsReluctant(targetElem))
		{
			/*
			 * Reluctant optional VAR: prefer skipping.  Explore the skip path
			 * first so it outranks the enter (match) path; if it reaches FIN
			 * the shortest match is found and the enter state is dropped.
			 * This mirrors the reluctant branch of nfa_advance_begin used by
			 * the leading-position and optional-group paths.
			 */
			nfa_advance_state(winstate, ctx, skipState, varMatched, firstPathOnly, currentPos);

			if (ctx->matchUpdated)
			{
				nfa_state_free(winstate, state);
				return;
			}

			nfa_append_state_unique(winstate, ctx, state, varMatched,
									firstPathOnly);
		}
		else
		{
			/* Greedy (or non-skippable): enter first, then skip */
			nfa_append_state_unique(winstate, ctx, state, varMatched,
									firstPathOnly);

			/* The walk of nfa_fast_finish() stopped at the VAR */
			if (ctx->matchUpdated)
			{
				if (skipState != NULL)
					nfa_state_free(winstate, skipState);
				return;
			}

			if (skipState != NULL)
				nfa_advance_state(winstate, ctx, skipState, varMatched, firstPathOnly, currentPos);
		}
	}
	else
	{
		nfa_advance_state(winstate, ctx, state, varMatched, firstPathOnly, currentPos);
	}
}

/*
 * nfa_advance_alt
 *
 * Handle ALT element: expand all branches in lexical order via DFS.
 *
 * ALT.next is the first branch's content and ALT.jump is that branch's
 * terminating SEP.  Each SEP.jump links to the next branch's SEP (-1 on the
 * last) and each SEP.next is the next branch's content.  The walk reads SEP
 * but never enters one -- states are always created at a branch's content.
 */
static void
nfa_advance_alt(WindowAggState *winstate, RPRNFAContext *ctx,
				RPRNFAState *state, RPRPatternElement *elem,
				RPRVarMatch *varMatched, bool firstPathOnly,
				int64 currentPos)
{
	RPRPattern *pattern = winstate->rpPattern;
	RPRPatternElement *elements = pattern->elements;
	RPRElemIdx	branchStart = elem->next;
	RPRElemIdx	sepIdx = elem->jump;

	while (sepIdx != RPR_ELEMIDX_INVALID)
	{
		RPRPatternElement *sepElem;
		RPRNFAState *newState;

		/* Create independent state at this branch's content */
		newState = nfa_state_clone(winstate, state);
		nfa_state_move(winstate, newState, branchStart);

		/* Recursively process this branch before the next */
		nfa_advance_state(winstate, ctx, newState, varMatched, firstPathOnly, currentPos);

		/*
		 * Branches are enumerated in preference order, so once one of them
		 * has recorded a match the later branches must not be explored: a
		 * later branch would either reach FIN in this same DFS and replace
		 * the preferred match, or park states that complete on a later row
		 * and replace it then.  Same technique as the reluctant paths in
		 * nfa_route_to_elem and nfa_advance_begin.
		 *
		 * PATTERN (A* | B) on a row where A is false and B is true: the A*
		 * branch is explored first, its skip path runs straight to FIN, and
		 * the empty match is recorded here.  Breaking leaves that match
		 * standing, which is what the preference order asks for.  Without the
		 * break, B would be expanded too, would match the row, and its
		 * one-row match would replace the empty one, as if the pattern were
		 * written (B | A*).
		 */
		if (ctx->matchUpdated)
			break;

		Assert(sepIdx >= 0 && sepIdx < pattern->numElements);
		sepElem = &elements[sepIdx];
		Assert(RPRElemIsSep(sepElem));

		/* The last branch's SEP has no link, ending the walk */
		branchStart = sepElem->next;
		sepIdx = sepElem->jump;
	}

	nfa_state_free(winstate, state);
}

/*
 * nfa_advance_begin
 *
 * Handle BEGIN element: group entry logic.
 * BEGIN is only visited at initial group entry; loop-back from END goes
 * directly to first child, bypassing BEGIN.  Per the count-clear policy the
 * group's own count slot is therefore already zero on entry (asserted below).
 * If min=0, creates a skip path past the group.
 */
static void
nfa_advance_begin(WindowAggState *winstate, RPRNFAContext *ctx,
				  RPRNFAState *state, RPRPatternElement *elem,
				  RPRVarMatch *varMatched, bool firstPathOnly,
				  int64 currentPos)
{
	RPRPattern *pattern = winstate->rpPattern;
	RPRPatternElement *elements = pattern->elements;
	RPRNFAState *skipState = NULL;

	/* The skip leaves through the END's exit without arriving at the END */
	RPRElemIdx	skipIdx = elements[elem->jump].next;

	/*
	 * Entry-side check of the count-clear policy: the group's own count slot
	 * is already zero here.  BEGIN is only visited at initial group entry,
	 * and the previous occupant of this depth slot cleared it on exit.
	 */
	Assert(nfa_state_count(winstate, state) == 0);

	/* Optional group: create skip path (but don't route yet) */
	if (RPRElemCanSkip(elem))
	{
		skipState = nfa_state_clone(winstate, state);

		/*
		 * As in nfa_route_to_elem, a skip that lands directly on an outer END
		 * still counts as an iteration of that END's group.
		 */
		nfa_state_exit_to(winstate, skipState, skipIdx);
	}

	if (skipState != NULL && RPRElemIsReluctant(elem))
	{
		/* Reluctant: skip first (prefer fewer iterations), enter second */
		nfa_route_to_elem(winstate, ctx, skipState,
						  &elements[skipIdx], varMatched, firstPathOnly, currentPos);

		/* The skip matched: do not enter the group over it */
		if (ctx->matchUpdated)
		{
			nfa_state_free(winstate, state);
			return;
		}

		nfa_mark_group_entered(winstate, elem);
		nfa_state_move(winstate, state, elem->next);
		nfa_route_to_elem(winstate, ctx, state,
						  &elements[state->elemIdx], varMatched, firstPathOnly, currentPos);
	}
	else
	{
		/*
		 * Greedy-or-non-optional: route to the first child.  For optional
		 * groups (skipState != NULL, greedy min=0) additionally create the
		 * skip path; for non-optional groups (skipState == NULL, min>0) the
		 * skip-path action is suppressed by the guard below.
		 */
		nfa_mark_group_entered(winstate, elem);
		nfa_state_move(winstate, state, elem->next);
		nfa_route_to_elem(winstate, ctx, state,
						  &elements[state->elemIdx], varMatched, firstPathOnly, currentPos);

		/* Entering matched: do not take the skip over it */
		if (ctx->matchUpdated)
		{
			if (skipState != NULL)
				nfa_state_free(winstate, skipState);
			return;
		}

		if (skipState != NULL)
		{
			nfa_route_to_elem(winstate, ctx, skipState,
							  &elements[skipIdx], varMatched, firstPathOnly, currentPos);
		}
	}
}

/*
 * nfa_advance_end
 *
 * Handle END element: group repetition logic.
 * Decides whether to loop back or exit based on count vs min/max.
 */
static void
nfa_advance_end(WindowAggState *winstate, RPRNFAContext *ctx,
				RPRNFAState *state, RPRPatternElement *elem,
				RPRVarMatch *varMatched, bool firstPathOnly,
				int64 currentPos)
{
	RPRPattern *pattern = winstate->rpPattern;
	RPRPatternElement *elements = pattern->elements;
	int32		count = nfa_state_count(winstate, state);

	if (!RPRElemCanExit(elem, count))
	{
		RPRPatternElement *jumpElem;
		RPRNFAState *ffState = NULL;
		RPRPatternElement *nextElem = NULL;

		/*----------
		 * Two paths are explored when the group body is nullable
		 * (RPR_ELEM_EMPTY_LOOP):
		 *
		 * 1. Loop-back path: attempt real matches in the next iteration
		 *    (state, modified below).
		 *
		 * 2. Fast-forward path: skip directly to after the group, treating
		 *    all remaining required iterations as empty matches (ffState).
		 *    Route to elem->next (not nfa_advance_end) to avoid creating
		 *    competing greedy/reluctant loop states.
		 *
		 * The body decides the order, not the group's own greed: the
		 * fast-forward comes first exactly when the body prefers the empty
		 * match (RPR_ELEM_EMPTY_PREFERRED).  If it then reaches FIN, the
		 * loop-back is dropped so a longer match cannot replace the preferred
		 * one -- mirroring the min<=count<max branch below.  The ffState
		 * snapshot is taken BEFORE modifying state, since both paths diverge
		 * from here.
		 *----------
		 */
		if (RPRElemCanEmptyLoop(elem))
		{
			ffState = nfa_state_clone(winstate, state);
			nextElem = nfa_state_exit_to(winstate, ffState, elem->next);
		}

		/*
		 * Prepare the loop-back state.  Visited marks are deliberately left
		 * in place; see the cycle guard in nfa_advance_state.
		 */
		nfa_state_move(winstate, state, elem->jump);
		jumpElem = &elements[state->elemIdx];

		if (ffState != NULL && RPRElemIsEmptyPreferred(elem))
		{
			/* Body prefers empty: take the fast-forward (exit) first */
			nfa_route_to_elem(winstate, ctx, ffState, nextElem,
							  varMatched, firstPathOnly, currentPos);

			/* The fast-forward matched: do not loop back over it */
			if (ctx->matchUpdated)
			{
				nfa_state_free(winstate, state);
				return;
			}

			/* Loop-back second */
			nfa_route_to_elem(winstate, ctx, state, jumpElem,
							  varMatched, firstPathOnly, currentPos);
		}
		else
		{
			/* Greedy (or non-nullable): loop-back first, fast-forward second */
			nfa_route_to_elem(winstate, ctx, state, jumpElem,
							  varMatched, firstPathOnly, currentPos);

			/* The loop-back matched: do not fast-forward over it */
			if (ctx->matchUpdated)
			{
				if (ffState != NULL)
					nfa_state_free(winstate, ffState);
				return;
			}

			if (ffState != NULL)
				nfa_route_to_elem(winstate, ctx, ffState, nextElem,
								  varMatched, firstPathOnly, currentPos);
		}
	}
	else if (!RPRElemCanLoop(elem, count))
	{
		/* Must exit: reached max iterations. */
		RPRPatternElement *nextElem;

		nextElem = nfa_state_exit_to(winstate, state, elem->next);

		nfa_route_to_elem(winstate, ctx, state, nextElem, varMatched, firstPathOnly, currentPos);
	}
	else
	{
		/*
		 * Between min and max (with at least one iteration) - can exit or
		 * loop. Greedy: loop first (prefer more iterations). Reluctant: exit
		 * first (prefer fewer iterations).
		 */
		RPRNFAState *exitState;
		RPRPatternElement *jumpElem;
		RPRPatternElement *nextElem;

		/*
		 * Create exit state first (need original counts before modifying
		 * state)
		 */
		exitState = nfa_state_clone(winstate, state);
		nextElem = nfa_state_exit_to(winstate, exitState, elem->next);

		/* Prepare loop state */
		nfa_state_move(winstate, state, elem->jump);
		jumpElem = &elements[state->elemIdx];

		if (RPRElemIsReluctant(elem))
		{
			/* Exit first (preferred for reluctant) */
			nfa_route_to_elem(winstate, ctx, exitState, nextElem,
							  varMatched, firstPathOnly, currentPos);

			/* The exit matched: do not loop over it */
			if (ctx->matchUpdated)
			{
				nfa_state_free(winstate, state);
				return;
			}

			/* Loop second */
			nfa_route_to_elem(winstate, ctx, state, jumpElem,
							  varMatched, firstPathOnly, currentPos);
		}
		else
		{
			/* Loop first (preferred for greedy) */
			nfa_route_to_elem(winstate, ctx, state, jumpElem,
							  varMatched, firstPathOnly, currentPos);

			/* The loop matched: do not exit over it */
			if (ctx->matchUpdated)
			{
				nfa_state_free(winstate, exitState);
				return;
			}

			/* Exit second */
			nfa_route_to_elem(winstate, ctx, exitState, nextElem,
							  varMatched, firstPathOnly, currentPos);
		}
	}
}

/*
 * nfa_advance_var
 *
 * Handle VAR element: loop/exit transitions.
 * The state has consumed the previous row - decide the next action.
 */
static void
nfa_advance_var(WindowAggState *winstate, RPRNFAContext *ctx,
				RPRNFAState *state, RPRPatternElement *elem,
				RPRVarMatch *varMatched, bool firstPathOnly,
				int64 currentPos)
{
	int32		count = nfa_state_count(winstate, state);

	Assert(RPRElemCanLoop(elem, count) || RPRElemCanExit(elem, count));

	/* elem->next must be a valid index for any reachable VAR */
	Assert(elem->next >= 0 &&
		   elem->next < winstate->rpPattern->numElements);

	if (RPRElemCanLoop(elem, count) && RPRElemCanExit(elem, count))
	{
		/*
		 * Both loop and exit possible. Greedy: loop first (prefer longer
		 * match). Reluctant: exit first (prefer shorter match).
		 */
		RPRNFAState *cloneState;
		RPRPatternElement *nextElem;

		/*
		 * Clone state for the first-priority path. For greedy, clone is the
		 * loop state; for reluctant, clone is the exit state.
		 */
		if (RPRElemIsReluctant(elem))
		{
			/* Clone for exit, original stays for loop */
			cloneState = nfa_state_clone(winstate, state);
			nextElem = nfa_state_exit_to(winstate, cloneState, elem->next);

			/* Exit first (preferred for reluctant) */
			nfa_route_to_elem(winstate, ctx, cloneState, nextElem,
							  varMatched, firstPathOnly, currentPos);

			/* The exit matched: do not loop over it */
			if (ctx->matchUpdated)
			{
				nfa_state_free(winstate, state);
				return;
			}

			/* Loop second */
			nfa_append_state_unique(winstate, ctx, state, varMatched,
									firstPathOnly);
		}
		else
		{
			/* Clone for loop, original used for exit */
			cloneState = nfa_state_clone(winstate, state);

			/* Loop first (preferred for greedy) */
			nfa_append_state_unique(winstate, ctx, cloneState, varMatched,
									firstPathOnly);

			/* The walk of nfa_fast_finish() stopped at the VAR */
			if (ctx->matchUpdated)
			{
				nfa_state_free(winstate, state);
				return;
			}

			/* Exit second */
			nextElem = nfa_state_exit_to(winstate, state, elem->next);

			nfa_route_to_elem(winstate, ctx, state, nextElem,
							  varMatched, firstPathOnly, currentPos);
		}
	}
	else if (!RPRElemCanExit(elem, count))
	{
		/*
		 * Below the minimum, so exiting is illegal and matching this VAR
		 * again on the current row is the only legal continuation.  The
		 * state's count already holds this VAR's matches so far, so keeping
		 * it where it is means matching it here, which consumes the row when
		 * it matches.  Dropping it instead would strand every quantifier
		 * below its minimum: A{2} B would lose its state after the first A
		 * match and never complete.
		 *
		 * No clone is needed.  With a single continuation, ownership of the
		 * original simply transfers to the list.
		 */
		nfa_append_state_unique(winstate, ctx, state, varMatched,
								firstPathOnly);
	}
	else
	{
		/* Exit only: advance to next element */
		RPRPatternElement *nextElem;

		nextElem = nfa_state_exit_to(winstate, state, elem->next);

		nfa_route_to_elem(winstate, ctx, state, nextElem, varMatched, firstPathOnly, currentPos);
	}
}

/*
 * nfa_advance_state
 *
 * Recursively process a single state through epsilon transitions.
 * DFS traversal ensures states are added to ctx->states in lexical order.
 */
static void
nfa_advance_state(WindowAggState *winstate, RPRNFAContext *ctx,
				  RPRNFAState *state, RPRVarMatch *varMatched, bool firstPathOnly,
				  int64 currentPos)
{
	RPRPattern *pattern = winstate->rpPattern;
	RPRPatternElement *elem;

	Assert(state->elemIdx >= 0 && state->elemIdx < pattern->numElements);

	/*
	 * Protect against stack overflow for deeply complex patterns, and bound
	 * how long the expansion runs uninterrupted: every cycle in this DFS
	 * passes back through here, so one check per entry bounds the interval by
	 * the recursion depth.
	 */
	check_stack_depth();
	CHECK_FOR_INTERRUPTS();

	/*
	 * Cycle detection.  Only a nullable END is marked, so a set bit means the
	 * body just derived an empty match for this iteration: a DFS takes only
	 * epsilon transitions, so no row was consumed since the last visit.
	 *
	 * Nothing else needs guarding: a revisit is a cycle only when it carries
	 * no progress, and any other loop-back has consumed a row.  Dropping one
	 * loses the match outright -- ((A | B B){1,3}){3} then finds nothing.
	 */
	if (winstate->nfaVisitedEnds[WORDNUM(state->elemIdx)] &
		((bitmapword) 1 << BITNUM(state->elemIdx)))
	{
		RPRPatternElement *hitElem = &pattern->elements[state->elemIdx];

		Assert(RPRElemIsEnd(hitElem) && RPRElemCanEmptyLoop(hitElem));

		if (RPRElemCanExit(hitElem, nfa_state_count(winstate, state)))
		{
			RPRPatternElement *nextElem;

			/* An END always has a valid exit target after finalization. */
			Assert(hitElem->next != RPR_ELEMIDX_INVALID);

			/*
			 * Leave the group here, and enumerate that exit at this rank
			 * rather than discarding the state: discarding demotes "leave the
			 * group" below the remaining alternatives, and a less-preferred
			 * branch then consumes rows the match should not have.  At or
			 * above the lower bound an empty iteration stops the quantifier
			 * (SQL/RPR follows Perl here).
			 */

			nextElem = nfa_state_exit_to(winstate, state, hitElem->next);

			nfa_route_to_elem(winstate, ctx, state, nextElem, varMatched, firstPathOnly, currentPos);
			return;
		}

		/*
		 * Below the lower bound the quantifier cannot exit, so fall through
		 * to the normal must-loop path.  Each empty iteration's arrival
		 * increment advances the count, so this reaches min and exits above.
		 * Clearing the marks here instead would also disarm the guard for
		 * nested reluctant loops, whose empty iterations then recurse without
		 * bound: (A (B*?)+?){2,} on a single matching row.
		 */
	}

	elem = &pattern->elements[state->elemIdx];

	/*
	 * Only a nullable END is ever tested; see the guard above.
	 *
	 * XXX this bounds the cycle, not the cost.  Leaving ALT and BEGIN
	 * unmarked lets them be re-entered any number of times within one
	 * expansion, so a run of alternations whose branches are all nullable
	 * enumerates paths rather than states: nfa_advance_alt() recurses once
	 * per branch and fillRPRPatternAlt() converges every branch tail on the
	 * same element, making k such alternations cost 2^k.  (A?|B?){30} takes
	 * over half an hour, and the recursion depth stays at k, so
	 * check_stack_depth() never fires.  Bounding the cost needs a revisit key
	 * of (elemIdx, counts); this bitmap identifies elemIdx alone.
	 */
	if (RPRElemCanEmptyLoop(elem))
		nfa_mark_visited(winstate, state->elemIdx);

	switch (elem->varId)
	{
		case RPR_VARID_FIN:
			nfa_add_matched_state(winstate, ctx, state, currentPos);
			break;

		case RPR_VARID_ALT:
			nfa_advance_alt(winstate, ctx, state, elem, varMatched, firstPathOnly, currentPos);
			break;

		case RPR_VARID_BEGIN:
			nfa_advance_begin(winstate, ctx, state, elem, varMatched, firstPathOnly, currentPos);
			break;

		case RPR_VARID_END:
			nfa_advance_end(winstate, ctx, state, elem, varMatched, firstPathOnly, currentPos);
			break;

		default:
			/* VAR element; a SEP should not land here */
			Assert(!RPRElemIsSep(elem) && RPRElemIsVar(elem));
			nfa_advance_var(winstate, ctx, state, elem, varMatched, firstPathOnly, currentPos);
			break;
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
 * Processes states in order, using recursive DFS to maintain lexical order.
 */
static void
nfa_step(WindowAggState *winstate, RPRNFAContext *ctx, RPRVarMatch *varMatched,
		 int64 currentPos)
{
	RPRPatternElement *elements = winstate->rpPattern->elements;
	RPRNFAState *states = ctx->states;
	RPRNFAState *state;
	bool		firstPathOnly = false;

	ctx->states = NULL;			/* Will rebuild */
	ctx->matchUpdated = false;
	ctx->lostToOlder = false;
	winstate->nfaAppendTail = NULL;
	nfa_sets_begin(winstate, currentPos);

	/* Process each state in lexical order (DFS order from the previous step) */
	while (states != NULL)
	{
		CHECK_FOR_INTERRUPTS();

		nfa_reset_visited(winstate);

		state = states;
		states = states->next;

		/*
		 * Boundary contract: state->next is reset to NULL here, before
		 * crossing into the epsilon-expansion DFS.  The inner branches
		 * (nfa_advance_var, nfa_advance_begin/end/alt) treat state->next as
		 * already-NULL and don't reset it themselves; the other linking site
		 * is nfa_append_state_unique, which sets it when appending to
		 * ctx->states.
		 */
		state->next = NULL;

		if (state->stateNo == 0)
			nfa_route_to_elem(winstate, ctx, state,
							  &elements[state->elemIdx], varMatched,
							  firstPathOnly, currentPos);
		else
			nfa_advance_state(winstate, ctx, state, varMatched, firstPathOnly,
							  currentPos);

		/*
		 * Early termination: if a FIN was newly reached in this step, the
		 * remaining states have worse lexical order and are dropped.
		 */
		if (ctx->matchUpdated && states != NULL)
		{
			nfa_state_free_list(winstate, states);
			break;
		}
	}

	/*
	 * States kept: the first may still end the match on the next row, ahead
	 * of any FIN the step reached at a lower rank.
	 */
	if (ctx->states != NULL)
	{
#ifndef USE_ASSERT_CHECKING
		/* Without RPR_ELEM_EXIT_MAY_FIN a VAR surely comes first */
		if (RPRElemExitMayFin(&elements[ctx->states->elemIdx]))
#endif
			nfa_fast_finish(winstate, ctx, currentPos + 1);
	}

	if (ctx->states == NULL && ctx->matchedState == NULL)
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
 * The walk starts with the context's set cleared, so that nothing the step
 * reached cuts its path, and leaves the state counters as they were.
 */
static void
nfa_fast_finish(WindowAggState *winstate, RPRNFAContext *ctx, int64 endPos)
{
	bool		stepMatched = ctx->matchUpdated;
	bool		reachesVar = nfa_first_path_reaches_var(winstate, ctx->states);
	int64		statesTotal = winstate->nfaStatesTotalCreated;
	int64		statesMax = winstate->nfaStatesMax;
	int64		statesMerged = winstate->nfaStatesMerged;
	RPRNFAState *first;

	/* Assert-enabled builds walk anyway, to check the answer */
#ifndef USE_ASSERT_CHECKING
	if (reachesVar)
		return;
#endif

	/* A match the step recorded ranks below the first state */
	ctx->matchUpdated = false;

	nfa_set_clear(&winstate->nfaSeen, RPR_SEEN_CTX);
	nfa_reset_visited(winstate);

	first = nfa_state_clone(winstate, ctx->states);
	first->next = NULL;
	nfa_advance_state(winstate, ctx, first, NULL, true, endPos);

	/* The walk's states are not counted */
	winstate->nfaStatesTotalCreated = statesTotal;
	winstate->nfaStatesMax = statesMax;
	winstate->nfaStatesMerged = statesMerged;

	/* A VAR came first: nothing was recorded */
	if (ctx->matchedState == NULL || ctx->matchEndRow != endPos)
	{
		ctx->matchUpdated = stepMatched;
		return;
	}
	Assert(!reachesVar);

	nfa_state_free_list(winstate, ctx->states);
	ctx->states = NULL;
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
	winstate->nfaHasDom = pattern->isMergeable && nfa_dom_init(winstate);

	/* The step way is used only when the pattern is mergeable */
	nfa_set_init(&winstate->nfaSeen, pattern->numStates,
				 RPR_SET_LEAF_STATES, pattern->isMergeable ? 2 : 1);
	winstate->nfaNumDefine = list_length(winstate->defineClauseExprs);
	if (winstate->nfaHasDom)
		nfa_set_init(&winstate->nfaDomBest, pattern->numStates,
					 RPR_MAP_LEAF_KEYS, 1);
	winstate->nfaStepRow = PG_INT64_MIN;
	winstate->nfaAppendTail = NULL;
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
	ctx->states = nfa_state_make(winstate);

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
	if (ctx->states != NULL)
	{
		nfa_state_free_list(winstate, ctx->states);
		winstate->nfaStepRow = PG_INT64_MIN;
	}
	if (ctx->matchedState != NULL)
		nfa_state_free(winstate, ctx->matchedState);

	ctx->next = winstate->nfaContextFree;
	ctx->states = NULL;
	ctx->matchStartRow = -1;
	ctx->matchEndRow = -1;
	ctx->lastProcessedRow = -1;
	ctx->matchedState = NULL;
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
		if (ctx->states == NULL)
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
			 * context is skipped by the states == NULL guard above, so it can
			 * only ever reach ctxFrameEnd, never overshoot it.  The Assert
			 * turns a future change that broke that invariant into an
			 * immediate failure rather than a silent slip past the boundary.
			 */
			Assert(currentPos <= ctxFrameEnd);

			if (currentPos == ctxFrameEnd)
			{
				/* Frame boundary reached: no row is left to consume */
				nfa_step(winstate, ctx, NULL, currentPos - 1);
				Assert(ctx->states == NULL);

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
		if (ctx->states == NULL && ctx->matchedState == NULL &&
			ctx->lostToOlder)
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
		if (ctx->states != NULL)
			continue;

		/* Skip the target context, to be looked at again next time */
		if (ctx == excludeCtx)
		{
			if (ctx->matchedState == NULL)
				winstate->nfaMaybeDead = true;
			continue;
		}

		/*
		 * Skip contexts that recorded a match (handled by SKIP logic).  Test
		 * matchedState, not matchEndRow: an empty match ends at matchStartRow
		 * - 1, so a row-length test would take it for a failure and count it
		 * as pruned or mismatched.
		 */
		if (ctx->matchedState != NULL)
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
 * when rows run out, so cleanup sees a uniform ctx->states == NULL across
 * every context.  By the time this runs, all genuine FIN reaches have
 * already been recorded in-flight; three shapes survive here:
 *
 *   - Pure pursuit (matchedState == NULL): VAR states waiting for input
 *     that never arrives (e.g., A+ B mid-pattern at partition end).
 *   - Empty-match candidate + pursuit (matchedState != NULL,
 *     matchEndRow < matchStartRow): a first-step FIN via skips recorded
 *     an empty match while VAR states are still chasing a longer one
 *     (e.g., greedy A*).
 *   - Real match + pursuit (matchedState != NULL,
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

		if (ctx->states != NULL)
		{
			nfa_step(winstate, ctx, NULL, lastPos);
			Assert(ctx->states == NULL);

			if (ctx->matchUpdated && winstate->rpSkipTo == ST_PAST_LAST_ROW)
				nfa_prune_skipped_contexts(winstate, ctx);
		}
	}
}
