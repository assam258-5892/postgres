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

#include "common/hashfn.h"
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

/* Matching engine; read by the planner (buildRPRPattern) */
int			debug_rpr_engine = RPR_ENGINE_NFA;
bool		debug_rpr_absorb = true;
bool		debug_rpr_dominate = false;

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
 * nfa_mark_visited) needs to be cleared; for small NFAs this is the whole
 * array, but for large NFAs whose DFS only reaches a few elements per step it
 * avoids walking the full bitmap.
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

/*
 * A step searches up to RPR_HASH_LINEAR_MAX stored states linearly, and so
 * does a merge pass over that many live states; beyond that they use the
 * state set (nfaHashSlots).
 */
#define RPR_HASH_LINEAR_MAX		3
#define RPR_HASH_MAX_SLOTS		((uint32) 1 << 30)

/* Forward declarations */
static RPRNFAState *nfa_state_make(WindowAggState *winstate);
static void nfa_state_free(WindowAggState *winstate, RPRNFAState *state);
static void nfa_state_free_list(WindowAggState *winstate, RPRNFAState *list);
static RPRNFAState *nfa_state_clone(WindowAggState *winstate, int16 elemIdx,
									int32 *counts, bool sourceAbsorbable);
static bool nfa_states_equal(WindowAggState *winstate, RPRNFAState *s1,
							 RPRNFAState *s2);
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
static void nfa_record_context_absorbed(WindowAggState *winstate, int64 absorbedLen);

static void nfa_update_absorption_flags(WindowAggState *winstate);
static bool nfa_states_covered(RPRPattern *pattern, RPRNFAContext *older,
							   RPRNFAContext *newer);
static void nfa_try_absorb_context(WindowAggState *winstate, RPRNFAContext *ctx);
static void nfa_absorb_contexts(WindowAggState *winstate);
static bool nfa_state_held_by_older(WindowAggState *winstate,
									RPRNFAContext *ctx, RPRNFAState *state);
static void nfa_merge_contexts(WindowAggState *winstate);
static void nfa_prune_skipped_contexts(WindowAggState *winstate,
									   RPRNFAContext *ctx);

static bool nfa_eval_var_match(WindowAggState *winstate,
							   RPRPatternElement *elem, RPRVarMatch *varMatched);
static void nfa_consume_var(WindowAggState *winstate, RPRNFAState *state);
static bool nfa_first_path_reaches_var(RPRPattern *pattern,
									   RPRNFAState *state);
static void nfa_fast_finish(WindowAggState *winstate, RPRNFAContext *ctx,
							int64 endPos);
static void nfa_route_to_elem(WindowAggState *winstate, RPRNFAContext *ctx,
							  RPRNFAState *state,
							  RPRPatternElement *targetElem,
							  RPRVarMatch *varMatched,
							  bool firstPathOnly, int64 currentPos);
static void nfa_advance_alt(WindowAggState *winstate, RPRNFAContext *ctx,
							RPRNFAState *state, RPRPatternElement *elem,
							RPRVarMatch *varMatched,
							bool firstPathOnly, int64 currentPos);
static void nfa_advance_begin(WindowAggState *winstate, RPRNFAContext *ctx,
							  RPRNFAState *state, RPRPatternElement *elem,
							  RPRVarMatch *varMatched,
							  bool firstPathOnly, int64 currentPos);
static void nfa_advance_end(WindowAggState *winstate, RPRNFAContext *ctx,
							RPRNFAState *state, RPRPatternElement *elem,
							RPRVarMatch *varMatched,
							bool firstPathOnly, int64 currentPos);
static void nfa_advance_var(WindowAggState *winstate, RPRNFAContext *ctx,
							RPRNFAState *state, RPRPatternElement *elem,
							RPRVarMatch *varMatched,
							bool firstPathOnly, int64 currentPos);
static void nfa_advance_state(WindowAggState *winstate, RPRNFAContext *ctx,
							  RPRNFAState *state,
							  RPRVarMatch *varMatched,
							  bool firstPathOnly, int64 currentPos);
static void nfa_step(WindowAggState *winstate, RPRNFAContext *ctx,
					 RPRVarMatch *varMatched, int64 currentPos);

static void nfa_invalidate_dependent_vars(WindowAggState *winstate,
										  RPRNFAContext *ctx,
										  int64 currentPos);

/*
 * For each row, every context takes a step: advance expands its states, which
 * have consumed the rows before it, through epsilon transitions, and match
 * evaluates each VAR reached against the row, keeping only a true one, which
 * consumes the row.  A context whose first state then goes to FIN first is
 * finished on the row (fast finish).  Absorb and merge then drop contexts an
 * older context already covers and states an older context already holds.
 * The step, per-element advance behaviour, the absorption and merge
 * arguments and the dual-flag contract are documented in README.rpr chapters
 * VIII to X and in the RPRNFAContext comment in nodes/execnodes.h.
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
		state = MemoryContextAlloc(winstate->partcontext, winstate->nfaStateSize);
	}

	/* Initialize entire state to zero */
	memset(state, 0, winstate->nfaStateSize);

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
 * Clone a state from the given elemIdx and counts.
 * isAbsorbable is computed immediately: inherited AND new element's flag.
 * Monotonic property: once false, stays false through all transitions.
 *
 * Caller is responsible for linking the returned state.
 */
static RPRNFAState *
nfa_state_clone(WindowAggState *winstate, int16 elemIdx,
				int32 *counts, bool sourceAbsorbable)
{
	RPRPattern *pattern = winstate->rpPattern;
	int			maxDepth = pattern->maxDepth;
	RPRNFAState *state = nfa_state_make(winstate);
	RPRPatternElement *elem = &pattern->elements[elemIdx];

	state->elemIdx = elemIdx;
	/* Every reachable caller passes a live state's counts; maxDepth >= 1. */
	Assert(counts != NULL && maxDepth > 0);
	memcpy(state->counts, counts, sizeof(int32) * maxDepth);

	/*
	 * Compute isAbsorbable immediately at transition time. isAbsorbable =
	 * sourceAbsorbable && (elem->flags & ABSORBABLE_BRANCH) Monotonic: once
	 * false, stays false (can't re-enter absorbable region).
	 */
	state->isAbsorbable = sourceAbsorbable && RPRElemIsAbsorbableBranch(elem);

	return state;
}

/*
 * nfa_state_exit_to
 *
 * Move state out of the construct owning depth and onto targetIdx, then
 * return the target element.  Callers route from there.
 *
 * Centralizes three conventions whose violations are silent:
 *
 * - Count-clear: zero the exited depth slot so the next occupant enters at
 *   zero (asserted on entry by nfa_advance_begin/nfa_route_to_elem).
 * - Arrival increment: landing on an END completes one iteration (the count
 *   stops growing where RPRCountIncrement() says).
 * - isAbsorbable is recomputed against the target and is monotonic.
 *   Reapplying it is idempotent, so clone and in-place callers share this path.
 */
static RPRPatternElement *
nfa_state_exit_to(WindowAggState *winstate, RPRNFAState *state, int depth,
				  int16 targetIdx)
{
	RPRPattern *pattern = winstate->rpPattern;
	RPRPatternElement *targetElem;

	state->counts[depth] = 0;
	state->elemIdx = targetIdx;
	targetElem = &pattern->elements[targetIdx];

	state->isAbsorbable = state->isAbsorbable &&
		RPRElemIsAbsorbableBranch(targetElem);

	if (RPRElemIsEnd(targetElem))
	{
		RPRCountIncrement(targetElem, state->counts[targetElem->depth]);
		Assert(RPRElemWithinMax(targetElem, state->counts[targetElem->depth]));
	}

	return targetElem;
}

/*
 * nfa_states_equal
 *
 * Check if two states are equivalent (same elemIdx and counts).  Used within
 * one context by nfa_append_state_unique() and across contexts by
 * nfa_merge_contexts().
 */
static bool
nfa_states_equal(WindowAggState *winstate, RPRNFAState *s1, RPRNFAState *s2)
{
	RPRPattern *pattern = winstate->rpPattern;
	RPRPatternElement *elem;
	int			compareDepth;

	if (s1->elemIdx != s2->elemIdx)
		return false;

	/*
	 * Compare counts up to current element's depth.  Two states sharing
	 * elemIdx are equivalent iff every enclosing-or-current depth count
	 * matches.
	 *
	 * The +1 is the slot arithmetic: comparing through depth N requires
	 * counts[0..N], i.e., N+1 entries.  Deeper slots (counts[d] with d >
	 * elem->depth) are excluded because they hold scratch state from inner
	 * groups.  Per the count-clear policy such a slot is zeroed when its
	 * owning element exits (see nfa_advance_var and the inline fast path in
	 * nfa_consume_var), so it must not participate in equivalence judgment.
	 *
	 * The comparison is nearly as fine as the future it stands for because of
	 * where RPRCountIncrement() stops counting.  An unbounded quantifier's
	 * count stops at Max(min, 1): RPRElemCanLoop() holds for every count and
	 * RPRElemCanExit() for every count >= min, so two states that differ only
	 * above min behave identically from here on, and the clamp makes them
	 * compare equal.  The one exception is the floor of 1, which keeps count
	 * 0 apart from count 1 for a min-0 quantifier so that isAbsorbable stays
	 * a function of the counts (asserted below).  Every reader of counts[]
	 * that decides something is unaffected by the clamp:
	 * RPRElemCanLoop/CanExit (constant above min, and the clamp never lowers
	 * a count below min), the cycle guard in nfa_advance_state() (CanExit,
	 * and below min counts still advance one by one), nfa_consume_var()'s
	 * inline exit chain (needs count >= max, which an unbounded element never
	 * satisfies; the ABSORBABLE_BRANCH test keeps it to bounded elements
	 * anyway), the count-clear asserts (read 0 only), the RPRElemWithinMax()
	 * asserts (always true for an unbounded element), and
	 * nfa_states_covered() (it compares counts[depth] alone, with >=, which
	 * the monotone clamp preserves; the only pairs it newly reports as
	 * covered differ above min at that depth, where the quantifier's own
	 * behaviour is the same, and whatever else covering needs is what the
	 * absorbability analysis establishes, independent of the value).  Without
	 * the clamp a diverging unbounded pattern that never reaches FIN, (A{2,}
	 * B)+ C with C never true for instance, keeps O(n^2) states that differ
	 * only above min.
	 */
	elem = &pattern->elements[s1->elemIdx];
	compareDepth = elem->depth + 1;

	if (memcmp(s1->counts, s2->counts, sizeof(int32) * compareDepth) != 0)
		return false;

	/* isAbsorbable follows from the element and the counts compared above */
	Assert(s1->isAbsorbable == s2->isAbsorbable);

	return true;
}

/*
 * nfa_state_hash
 *
 * Hash what nfa_states_equal() compares: elemIdx and the counts through the
 * element's depth.
 */
static inline uint32
nfa_state_hash(RPRPattern *pattern, RPRNFAState *state)
{
	int			depth = pattern->elements[state->elemIdx].depth;
	uint32		h = murmurhash32((uint32) state->elemIdx);

	for (int d = 0; d <= depth; d++)
		h = hash_combine(h, murmurhash32((uint32) state->counts[d]));

	return h;
}

/*
 * nfa_hash_start
 *
 * Empty the state set and give it room for nstates states at a load factor
 * of at most 1/2.  Only the slots in use are cleared, so a small set stays
 * in few cache lines.  More than RPR_HASH_MAX_SLOTS / 2 states is an error.
 */
static void
nfa_hash_start(WindowAggState *winstate, int64 nstates)
{
	uint32		nslots;

	if (nstates > RPR_HASH_MAX_SLOTS / 2)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("too many row pattern matching states")));
	nslots = pg_nextpower2_32((uint32) nstates * 2);

	if (nslots > winstate->nfaHashAllocated)
	{
		if (winstate->nfaHashSlots != NULL)
			pfree(winstate->nfaHashSlots);
		winstate->nfaHashSlots =
			MemoryContextAllocExtended(winstate->partcontext,
									   sizeof(RPRNFAHashSlot) * nslots,
									   MCXT_ALLOC_HUGE);
		winstate->nfaHashAllocated = nslots;
	}

	memset(winstate->nfaHashSlots, 0, sizeof(RPRNFAHashSlot) * nslots);
	winstate->nfaHashNSlots = nslots;
	winstate->nfaHashNEntries = 0;
}

/*
 * nfa_hash_add
 *
 * Add state to the set unless an equal state is there; return whether it
 * was added.  The caller keeps the set at most half full.
 */
static inline bool
nfa_hash_add(WindowAggState *winstate, RPRNFAState *state)
{
	uint32		hash = nfa_state_hash(winstate->rpPattern, state);
	uint32		mask = winstate->nfaHashNSlots - 1;
	RPRNFAHashSlot *slot;

	Assert(winstate->nfaHashNEntries < winstate->nfaHashNSlots);

	for (uint32 i = hash & mask;; i = (i + 1) & mask)
	{
		slot = &winstate->nfaHashSlots[i];
		if (slot->state == NULL)
			break;
		if (slot->hash == hash &&
			nfa_states_equal(winstate, slot->state, state))
			return false;
	}

	slot->state = state;
	slot->hash = hash;
	winstate->nfaHashNEntries++;

	return true;
}

/*
 * nfa_hash_fill
 *
 * Rebuild the set from a list of distinct states, with room for nstates.
 */
static void
nfa_hash_fill(WindowAggState *winstate, RPRNFAState *list, int64 nstates)
{
	nfa_hash_start(winstate, nstates);
	for (; list != NULL; list = list->next)
	{
		bool		added PG_USED_FOR_ASSERTS_ONLY;

		added = nfa_hash_add(winstate, list);
		Assert(added);
	}
}

/*
 * nfa_append_state_unique
 *
 * Evaluate the VAR the state has reached against the current row.  A false
 * one is freed; a true one consumes the row and is added to the end of the
 * ctx->states linked list, but only if a duplicate state is not already
 * present.  Earlier states have better lexical order (DFS traversal order),
 * so existing wins; the new state is freed when a duplicate is found.
 */
static void
nfa_append_state_unique(WindowAggState *winstate, RPRNFAContext *ctx,
						RPRNFAState *state, RPRVarMatch *varMatched,
						bool firstPathOnly)
{
	RPRNFAState *s;
	RPRNFAState *tail = NULL;
	int			nstates = 0;

	/*
	 * The first-path walk of nfa_fast_finish() stops at the first VAR, before
	 * evaluating it; matchUpdated cuts every path after this one.
	 */
	if (firstPathOnly)
	{
		nfa_state_free(winstate, state);
		ctx->matchUpdated = true;
		return;
	}

	/*
	 * Nothing is parked once this step has recorded: a state kept here
	 * survives to the next row, where it could complete and replace the match
	 * that outranks it.
	 */
	Assert(!ctx->matchUpdated);

	/* Every state routed here sits on a VAR */
	Assert(RPRElemIsVar(&winstate->rpPattern->elements[state->elemIdx]));

	if (!nfa_eval_var_match(winstate,
							&winstate->rpPattern->elements[state->elemIdx],
							varMatched))
	{
		nfa_state_free(winstate, state);
		return;
	}

	/* Compare after consuming: the END chain may move the state */
	nfa_consume_var(winstate, state);

	/*
	 * Check for a duplicate and find the tail.  A duplicate has better
	 * lexical order, so the new state is discarded.  A short list is searched
	 * as it is; once it holds RPR_HASH_LINEAR_MAX states the step keeps them
	 * in the state set too.
	 */
	if (winstate->nfaHashNSlots == 0)
	{
		for (s = ctx->states; s != NULL; s = s->next)
		{
			if (nfa_states_equal(winstate, s, state))
			{
				nfa_state_free(winstate, state);
				winstate->nfaStatesMerged++;
				return;
			}
			tail = s;
			nstates++;
		}

		if (nstates >= RPR_HASH_LINEAR_MAX)
		{
			nfa_hash_fill(winstate, ctx->states, (int64) nstates * 2);
			(void) nfa_hash_add(winstate, state);
			winstate->nfaStepTail = state;
		}
	}
	else
	{
		/* Keep the set at most half full */
		if (winstate->nfaHashNEntries * 2 >= winstate->nfaHashNSlots)
			nfa_hash_fill(winstate, ctx->states,
						  (int64) winstate->nfaHashNEntries * 2);

		if (!nfa_hash_add(winstate, state))
		{
#ifdef USE_ASSERT_CHECKING
			/* The equal state is on the list */
			for (s = ctx->states; s != NULL; s = s->next)
				if (nfa_states_equal(winstate, s, state))
					break;
			Assert(s != NULL);
#endif
			nfa_state_free(winstate, state);
			winstate->nfaStatesMerged++;
			return;
		}

#ifdef USE_ASSERT_CHECKING
		/* The set holds the states of the list, which ends at the tail */
		for (s = ctx->states; s != NULL; s = s->next)
		{
			Assert(!nfa_states_equal(winstate, s, state));
			Assert(s->next != NULL || s == winstate->nfaStepTail);
		}
#endif

		tail = winstate->nfaStepTail;
		winstate->nfaStepTail = state;
	}

	/* No duplicate, add at end */
	state->next = NULL;
	if (tail == NULL)
		ctx->states = state;
	else
		tail->next = state;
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
	 * One advance records at most one match.  The guards below stop every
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
		ctx->pikeThreads = NULL;
		ctx->pikeCapThreads = 0;
	}

	ctx->next = NULL;
	ctx->prev = NULL;
	ctx->states = NULL;
	ctx->matchStartRow = -1;
	ctx->matchEndRow = -1;
	ctx->lastProcessedRow = -1;
	ctx->matchedState = NULL;
	ctx->matchUpdated = false;
	ctx->pikeNThreads = 0;

	/* Initialize two-flag absorption design based on pattern */
	ctx->hasAbsorbableState = winstate->rpPattern->isAbsorbable;
	ctx->allStatesAbsorbable = winstate->rpPattern->isAbsorbable;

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
 * Called when tracking match/mismatch/absorbed/skipped lengths.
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
 * nfa_record_context_absorbed
 *
 * Record an absorbed context in statistics.
 */
static void
nfa_record_context_absorbed(WindowAggState *winstate, int64 absorbedLen)
{
	winstate->nfaContextsAbsorbed++;
	nfa_update_length_stats(winstate->nfaContextsAbsorbed,
							&winstate->nfaAbsorbedLen,
							absorbedLen);
}

/*
 * nfa_update_absorption_flags
 *
 * Update every live context's absorption flags after state changes.
 *
 * Two flags control absorption behavior:
 *   hasAbsorbableState: true if context has at least one absorbable state.
 *     This flag is monotonic (true -> false only). Once all absorbable states
 *     die, no new absorbable states can be created through transitions.
 *   allStatesAbsorbable: true if ALL states in context are absorbable and no
 *     match is recorded.  Dynamic (false -> true as non-absorbable states die
 *     off), except that a recorded match pins it false: absorbing would free
 *     a match no absorbing context can reproduce.
 *
 * Optimization: Once hasAbsorbableState becomes false, both flags remain false
 * permanently, so we skip recalculation.
 */
static void
nfa_update_absorption_flags(WindowAggState *winstate)
{
	if (!winstate->rpPattern->isAbsorbable)
		return;

	for (RPRNFAContext *ctx = winstate->nfaContext; ctx != NULL; ctx = ctx->next)
	{
		bool		hasAbsorbable = false;
		bool		allAbsorbable = true;

		/*
		 * Optimization: Once hasAbsorbableState becomes false, it stays
		 * false. No need to recalculate - both flags remain false
		 * permanently.
		 */
		if (!ctx->hasAbsorbableState)
		{
			ctx->allStatesAbsorbable = false;
			continue;
		}

		/* No states means no absorbable states */
		if (ctx->states == NULL)
		{
			ctx->hasAbsorbableState = false;
			ctx->allStatesAbsorbable = false;
			continue;
		}

		/*
		 * Iterate through all states to check absorption status. Uses
		 * state->isAbsorbable which tracks if state is in absorbable region.
		 * This is different from RPRElemIsAbsorbable(elem) which checks
		 * comparison point.
		 */
		for (RPRNFAState *state = ctx->states; state != NULL; state = state->next)
		{
			CHECK_FOR_INTERRUPTS();

			if (state->isAbsorbable)
				hasAbsorbable = true;
			else
				allAbsorbable = false;
		}

		/*
		 * A recorded match makes this context non-absorbable: absorption
		 * would free the match, which no absorbing context can reproduce.
		 */
		if (ctx->matchedState != NULL)
			allAbsorbable = false;

		ctx->hasAbsorbableState = hasAbsorbable;
		ctx->allStatesAbsorbable = allAbsorbable;
	}
}

/*
 * nfa_states_covered
 *
 * Check if all states in newer context are "covered" by older context.
 *
 * A newer state is covered when older context has an absorbable state at the
 * same pattern element (elemIdx) with count >= newer's count at that depth.
 * The covering state must be absorbable because only absorbable states can
 * guarantee to produce superset matches.
 *
 * If all newer states are covered, newer context's eventual matches will be
 * a subset of older context's matches, making newer redundant.
 */
static bool
nfa_states_covered(RPRPattern *pattern, RPRNFAContext *older, RPRNFAContext *newer)
{
	RPRNFAState *newerState;

	for (newerState = newer->states; newerState != NULL; newerState = newerState->next)
	{
		RPRNFAState *olderState;
		RPRPatternElement *elem;
		int			depth;
		bool		found = false;

		/* All states are absorbable (caller checks allStatesAbsorbable) */
		elem = &pattern->elements[newerState->elemIdx];
		depth = elem->depth;

		/*
		 * Only compare at absorption comparison points (RPR_ELEM_ABSORBABLE).
		 * Comparison points are where count-dominance guarantees the newer
		 * context's future matches are a subset of the older's.
		 */
		if (!RPRElemIsAbsorbable(elem))
			return false;

		for (olderState = older->states; olderState != NULL; olderState = olderState->next)
		{
			CHECK_FOR_INTERRUPTS();

			/* Covering state must also be absorbable */
			if (olderState->isAbsorbable &&
				olderState->elemIdx == newerState->elemIdx &&
				olderState->counts[depth] >= newerState->counts[depth])
			{
				found = true;
				break;
			}
		}

		if (!found)
			return false;
	}

	return true;
}

/*
 * nfa_try_absorb_context
 *
 * Try to absorb ctx (newer) into an older in-progress context.  If one is
 * found, ctx is unlinked and freed here.
 *
 * Absorption requires three conditions:
 *   1. ctx must have all states absorbable (allStatesAbsorbable).
 *      If ctx has any non-absorbable state, it may produce unique matches.
 *   2. older must have at least one absorbable state (hasAbsorbableState).
 *      Without absorbable states, older cannot cover newer's states.
 *   3. All ctx states must be covered by older's absorbable states.
 *      This ensures older will produce all matches that ctx would produce.
 *
 * Context list is ordered by creation time (oldest first via prev chain).
 * Each row creates at most one context, so earlier contexts have smaller
 * matchStartRow values.
 */
static void
nfa_try_absorb_context(WindowAggState *winstate, RPRNFAContext *ctx)
{
	RPRPattern *pattern = winstate->rpPattern;
	RPRNFAContext *older;

	/* Early exit: ctx must have all states absorbable */
	if (!ctx->allStatesAbsorbable)
		return;

	for (older = ctx->prev; older != NULL; older = older->prev)
	{
		CHECK_FOR_INTERRUPTS();

		/*
		 * By invariant: ctx->prev chain is in creation order (oldest first),
		 * and each row creates at most one context. So all contexts in this
		 * chain have matchStartRow < ctx->matchStartRow.
		 */

		/* Older must also be in-progress */
		if (older->states == NULL)
			continue;

		/* Older must have at least one absorbable state */
		if (!older->hasAbsorbableState)
			continue;

		/* Check if all newer states are covered by older */
		if (nfa_states_covered(pattern, older, ctx))
		{
			int64		absorbedLen = ctx->lastProcessedRow - ctx->matchStartRow + 1;

			ExecRPRFreeContext(winstate, ctx);
			nfa_record_context_absorbed(winstate, absorbedLen);
			return;
		}
	}
}

/*
 * nfa_absorb_contexts
 *
 * Absorb redundant contexts to reduce memory usage and computation.
 *
 * For patterns like A+, newer contexts starting later will produce subset
 * matches of older contexts whose counts are at least as high. By absorbing
 * these redundant contexts early, we avoid duplicate work.
 *
 * Iterates from tail (newest) toward head (oldest) via prev chain.
 * Only in-progress contexts (states != NULL) are candidates for absorption;
 * completed contexts represent valid match results.
 */
static void
nfa_absorb_contexts(WindowAggState *winstate)
{
	RPRNFAContext *nextCtx;

	if (!winstate->rpPattern->isAbsorbable)
		return;

	for (RPRNFAContext *ctx = winstate->nfaContextTail; ctx != NULL; ctx = nextCtx)
	{
		nextCtx = ctx->prev;

		/*
		 * Only absorb in-progress contexts; completed contexts are valid
		 * results
		 */
		if (ctx->states != NULL)
			nfa_try_absorb_context(winstate, ctx);
	}
}

/*
 * nfa_state_held_by_older
 *
 * Does a context older than ctx hold a state equal to state?
 */
static bool
nfa_state_held_by_older(WindowAggState *winstate, RPRNFAContext *ctx,
						RPRNFAState *state)
{
	for (RPRNFAContext *older = ctx->prev; older != NULL; older = older->prev)
	{
		for (RPRNFAState *s = older->states; s != NULL; s = s->next)
		{
			CHECK_FOR_INTERRUPTS();

			if (nfa_states_equal(winstate, s, state))
				return true;
		}
	}

	return false;
}

/*
 * nfa_merge_contexts
 *
 * Drop each state of a newer context that equals a state of an older one,
 * and free a context left with no states and no match.  Under the conditions
 * isMergeable stands for, the newer copy never decides a result; see
 * README.rpr IX-7.
 */
static void
nfa_merge_contexts(WindowAggState *winstate)
{
	RPRNFAContext *ctx;
	RPRNFAContext *next;
	bool		useHash;

	if (!winstate->rpPattern->isMergeable)
		return;

	/* Nothing to merge unless two contexts still hold states */
	for (ctx = winstate->nfaContext; ctx != NULL; ctx = ctx->next)
		if (ctx->states != NULL)
			break;
	if (ctx == NULL)
		return;
	for (next = ctx->next; next != NULL; next = next->next)
		if (next->states != NULL)
			break;
	if (next == NULL)
		return;

	/*
	 * With more than RPR_HASH_LINEAR_MAX live states, put the states kept
	 * into the state set, oldest context first.  A context holds no two equal
	 * states, so a state found in the set belongs to an older context.
	 */
	useHash = (winstate->nfaStatesActive > RPR_HASH_LINEAR_MAX);
	if (useHash)
	{
		nfa_hash_start(winstate, winstate->nfaStatesActive);
		for (RPRNFAState *s = ctx->states; s != NULL; s = s->next)
			(void) nfa_hash_add(winstate, s);
	}

	/* The first context holding states has nothing older to compare with */
	for (ctx = ctx->next; ctx != NULL; ctx = next)
	{
		RPRNFAState **prevPtr = &ctx->states;
		RPRNFAState *state;
		RPRNFAState *nextState;

		next = ctx->next;

		if (ctx->states == NULL)
			continue;

		for (state = ctx->states; state != NULL; state = nextState)
		{
			bool		held;

			nextState = state->next;

			if (useHash)
			{
				CHECK_FOR_INTERRUPTS();
				held = !nfa_hash_add(winstate, state);
				Assert(held == nfa_state_held_by_older(winstate, ctx, state));
			}
			else
				held = nfa_state_held_by_older(winstate, ctx, state);

			if (!held)
			{
				prevPtr = &state->next;
				continue;
			}

			*prevPtr = nextState;
			nfa_state_free(winstate, state);
			winstate->nfaStatesCrossMerged++;
		}

		if (ctx->states == NULL && ctx->matchedState == NULL)
		{
			ExecRPRFreeContext(winstate, ctx);
			winstate->nfaContextsMerged++;
		}
	}
}

/*
 * Dominance across contexts (experiment).
 *
 * An unbounded loop with min >= 2 keeps counting below min, so two states
 * that differ only in that count are not equal, yet the one with the larger
 * count can do everything the other can.  Each VAR gets the depth of the
 * nearest such loop (itself or an enclosing group), or -1.  A nullable group
 * stops the search, and a group holding one never qualifies.
 */
typedef struct RPRDomEntry
{
	RPRNFAState *state;
	uint32		hash;
	int32		best;
	char		status;
} RPRDomEntry;

typedef struct RPRDomScratch
{
	struct rprdom_hash *tb;
	int8	   *slot;			/* [numElements] */
	bool		any;
} RPRDomScratch;

static uint32 nfa_dom_hash(WindowAggState *winstate, RPRNFAState *state);
static bool nfa_dom_equal(WindowAggState *winstate, RPRNFAState *a,
						  RPRNFAState *b);

#define SH_PREFIX		rprdom
#define SH_ELEMENT_TYPE	RPRDomEntry
#define SH_KEY_TYPE		RPRNFAState *
#define SH_KEY			state
#define SH_HASH_KEY(tb, key)	nfa_dom_hash((WindowAggState *) (tb)->private_data, key)
#define SH_EQUAL(tb, a, b)	nfa_dom_equal((WindowAggState *) (tb)->private_data, a, b)
#define SH_STORE_HASH
#define SH_GET_HASH(tb, a)	((a)->hash)
#define SH_SCOPE		static inline
#define SH_DECLARE
#define SH_DEFINE
#include "lib/simplehash.h"

static uint32
nfa_dom_hash(WindowAggState *winstate, RPRNFAState *state)
{
	RPRDomScratch *ds = (RPRDomScratch *) winstate->nfaDomScratch;
	RPRPatternElement *elem = &winstate->rpPattern->elements[state->elemIdx];
	int			slot = ds->slot[state->elemIdx];
	uint32		h = murmurhash32((uint32) state->elemIdx);

	for (int k = 0; k <= elem->depth; k++)
		h = hash_combine(h, murmurhash32((uint32) (k == slot ? 0 : state->counts[k])));
	return h;
}

static bool
nfa_dom_equal(WindowAggState *winstate, RPRNFAState *a, RPRNFAState *b)
{
	RPRDomScratch *ds = (RPRDomScratch *) winstate->nfaDomScratch;
	RPRPatternElement *elem;
	int			slot;

	if (a->elemIdx != b->elemIdx)
		return false;
	elem = &winstate->rpPattern->elements[a->elemIdx];
	slot = ds->slot[a->elemIdx];
	for (int k = 0; k <= elem->depth; k++)
		if (k != slot && a->counts[k] != b->counts[k])
			return false;
	return true;
}

/* Does the group ending at END g hold a group that can loop on empty? */
static bool
nfa_group_has_nullable(RPRPattern *pattern, int g)
{
	RPRPatternElement *end = &pattern->elements[g];

	for (int k = g - 1; k >= 0; k--)
	{
		RPRPatternElement *e = &pattern->elements[k];

		if (RPRElemIsBegin(e) && e->depth == end->depth)
			break;
		if (RPRElemIsEnd(e) && RPRElemCanEmptyLoop(e))
			return true;
	}
	return false;
}

static int8
nfa_compute_dom_slot(RPRPattern *pattern, int i)
{
	RPRPatternElement *elem = &pattern->elements[i];
	int			depth;

	if (!RPRElemIsVar(elem))
		return -1;
	if (RPRElemIsUnbounded(elem) && elem->min >= 2)
		return (int8) elem->depth;

	/* walk the enclosing groups, innermost first */
	depth = elem->depth;
	for (int g = i + 1; g < pattern->numElements && depth > 0; g++)
	{
		RPRPatternElement *e = &pattern->elements[g];

		if (!RPRElemIsEnd(e) || e->depth != depth - 1)
			continue;
		if (RPRElemCanEmptyLoop(e))
			return -1;
		if (RPRElemIsUnbounded(e) && e->min >= 2 &&
			!nfa_group_has_nullable(pattern, g))
			return (int8) e->depth;
		depth = e->depth;
	}
	return -1;
}

/*
 * nfa_dominate_contexts
 *
 * Drop each state of a newer context that a state of an older context
 * dominates, and free a context left with no states and no match.  Each
 * context's states are checked before any of them is entered, so a context
 * never drops its own states.
 */
static void
nfa_dominate_contexts(WindowAggState *winstate)
{
	RPRDomScratch *ds = (RPRDomScratch *) winstate->nfaDomScratch;
	RPRNFAContext *next;

	if (!winstate->rpPattern->isMergeable)
		return;

	if (ds == NULL)
	{
		MemoryContext cxt = winstate->ss.ps.state->es_query_cxt;
		RPRPattern *pattern = winstate->rpPattern;

		ds = MemoryContextAllocZero(cxt, sizeof(RPRDomScratch));
		ds->slot = MemoryContextAlloc(cxt, sizeof(int8) * pattern->numElements);
		for (int i = 0; i < pattern->numElements; i++)
		{
			ds->slot[i] = nfa_compute_dom_slot(pattern, i);
			if (ds->slot[i] >= 0)
				ds->any = true;
		}
		winstate->nfaDomScratch = ds;
		ds->tb = rprdom_create(cxt, 64, winstate);
	}
	else
		rprdom_reset(ds->tb);

	if (!ds->any)
		return;

	for (RPRNFAContext *ctx = winstate->nfaContext; ctx != NULL; ctx = next)
	{
		RPRNFAState **prevp;
		RPRNFAState *snext;

		next = ctx->next;

		if (ctx->states == NULL)
			continue;

		prevp = &ctx->states;
		for (RPRNFAState *st = ctx->states; st != NULL; st = snext)
		{
			int			slot = ds->slot[st->elemIdx];
			RPRDomEntry *de;

			snext = st->next;
			CHECK_FOR_INTERRUPTS();
			if (slot >= 0 &&
				(de = rprdom_lookup(ds->tb, st)) != NULL &&
				de->best >= st->counts[slot])
			{
				*prevp = snext;
				nfa_state_free(winstate, st);
				winstate->nfaStatesCrossMerged++;
			}
			else
				prevp = &st->next;
		}

		if (ctx->states == NULL)
		{
			if (ctx->matchedState == NULL)
			{
				Assert(ctx != winstate->nfaContext);
				ExecRPRFreeContext(winstate, ctx);
				winstate->nfaContextsMerged++;
			}
			continue;
		}

		for (RPRNFAState *st = ctx->states; st != NULL; st = st->next)
		{
			int			slot = ds->slot[st->elemIdx];
			bool		found;
			RPRDomEntry *de;

			if (slot < 0)
				continue;
			de = rprdom_insert(ds->tb, st, &found);
			de->best = found ? Max(de->best, st->counts[slot]) : st->counts[slot];
		}
	}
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
		 * A fast finish prunes the contexts still running before they step on
		 * its row, the match's last row: count them through that row.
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
 * lazy: the variable's DEFINE predicate is evaluated here the first time a
 * state reaches the variable (cache is RPR_VAR_UNEVALUATED), then cached, so a
 * variable that no active state tests at this row is never evaluated.  This
 * matches ISO/IEC 19075-5, where a Boolean condition is evaluated only with
 * the current row tentatively mapped to that variable.  A NULL varMatched
 * makes every VAR not match: nfa_step() is called that way at a frame
 * boundary and at partition-end finalization, where no row is left to
 * consume and only FIN can still be reached.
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
static bool
nfa_eval_var_match(WindowAggState *winstate, RPRPatternElement *elem,
				   RPRVarMatch *varMatched)
{
	/* This function should only be called for VAR elements */
	Assert(RPRElemIsVar(elem));

	return ExecRPREvalVar(winstate, elem->varId, varMatched);
}

/*
 * ExecRPREvalVar
 *
 * Body of nfa_eval_var_match(), keyed by varId so the pike engine shares the
 * same lazy per-row cache.
 */
bool
ExecRPREvalVar(WindowAggState *winstate, RPRVarId varId,
			   RPRVarMatch *varMatched)
{
	if (varMatched == NULL)
		return false;

	if (varId >= list_length(winstate->defineClauseExprs))
		return true;

	/* Lazily evaluate this variable's DEFINE predicate on first use. */
	if (varMatched[varId] == RPR_VAR_UNEVALUATED)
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
 * nfa_consume_var
 *
 * The state's VAR matched the current row: count the match.
 *
 * A VAR that reached its max count with END next is moved on through the
 * END-element chain to the absorption comparison point, so that absorption
 * compares it there.  Only the deterministic exit is handled.  An unbounded
 * VAR's count stops below RPR_QUANTITY_INF, so count >= max alone already
 * excludes it; the absorbable-region test excludes it as well, since an
 * unbounded VAR inside a group that still loops does not pass.
 */
static void
nfa_consume_var(WindowAggState *winstate, RPRNFAState *state)
{
	RPRPatternElement *elements = winstate->rpPattern->elements;
	RPRPatternElement *elem = &elements[state->elemIdx];
	int			depth = elem->depth;
	int32		count = state->counts[depth];

	/*
	 * Count the match.  An unbounded VAR's count stops at Max(min, 1), past
	 * which the value no longer matters; see nfa_states_equal().
	 */
	RPRCountIncrement(elem, count);

	/* Max constraint should not be exceeded */
	Assert(RPRElemWithinMax(elem, count));

	state->counts[depth] = count;

	/*
	 * In nested patterns like ((A (B C){2}){2})+, a VAR reaching its max
	 * triggers an exit cascade: inner END increments inner group count, which
	 * may itself reach max, requiring an exit to the next outer END.  The
	 * loop below walks this chain.
	 *
	 * ABSORBABLE_BRANCH marks elements inside the absorbable region;
	 * ABSORBABLE marks the outermost comparison point where count-dominance
	 * is evaluated.  We chain through BRANCH elements until reaching the
	 * ABSORBABLE point or an element that can still loop (count < max).
	 */
	if (RPRElemIsAbsorbableBranch(elem) &&
		!RPRElemIsAbsorbable(elem) &&
		count >= elem->max &&
		RPRElemIsEnd(&elements[elem->next]))
	{
		RPRPatternElement *endElem = &elements[elem->next];
		int			endDepth = endElem->depth;
		int32		endCount = state->counts[endDepth];

		/* Increment group count */
		RPRCountIncrement(endElem, endCount);
		Assert(RPRElemWithinMax(endElem, endCount));

		state->elemIdx = elem->next;
		state->counts[endDepth] = endCount;

		/*
		 * Leaf VAR exited (reached max): clear its own count so the next
		 * occupant enters with zero, as nfa_advance_var does on exit (this
		 * inline path replaces that exit).  depth > endDepth, so this leaves
		 * the group count just written intact.
		 */
		Assert(endDepth < depth);
		state->counts[depth] = 0;

		/*
		 * Chain through END elements within the absorbable region
		 * (ABSORBABLE_BRANCH) until reaching the comparison point
		 * (ABSORBABLE).  Continue only on must-exit path (count >= max) with
		 * END next.
		 */
		while (RPRElemIsAbsorbableBranch(endElem) &&
			   !RPRElemIsAbsorbable(endElem) &&
			   endCount >= endElem->max &&
			   RPRElemIsEnd(&elements[endElem->next]))
		{
			RPRPatternElement *outerEnd = &elements[endElem->next];
			int			outerDepth = outerEnd->depth;
			int32		outerCount = state->counts[outerDepth];

			/*
			 * Exit this intermediate group: clear its own count (count-clear
			 * policy).  It sits below the absorbable comparison point, so it
			 * is excluded from the dominance comparison; the comparison point
			 * where the chain stops keeps its count.
			 */
			state->counts[endDepth] = 0;

			/* Increment outer group count */
			RPRCountIncrement(outerEnd, outerCount);
			Assert(RPRElemWithinMax(outerEnd, outerCount));

			state->elemIdx = endElem->next;
			state->counts[outerDepth] = outerCount;

			/* Advance to next END in chain */
			endElem = outerEnd;
			endDepth = outerDepth;
			endCount = outerCount;
		}
	}
}

/*
 * nfa_route_to_elem
 *
 * Route state to the target element.  If VAR, match it against the row
 * (nfa_append_state_unique) and process skip path if optional.  Otherwise,
 * continue epsilon expansion via recursion.
 */
static void
nfa_route_to_elem(WindowAggState *winstate, RPRNFAContext *ctx,
				  RPRNFAState *state, RPRPatternElement *targetElem,
				  RPRVarMatch *varMatched,
				  bool firstPathOnly, int64 currentPos)
{
	if (RPRElemIsVar(targetElem))
	{
		RPRNFAState *skipState = NULL;

		/*
		 * Entry-side check of the count-clear policy: a VAR is always routed
		 * to with a clean slot.  Each element zeroes its own count on exit,
		 * so a nonzero count here would be a leak from an earlier element
		 * (see nfa_advance_var / nfa_advance_end exit handling and the inline
		 * fast path in nfa_consume_var).
		 */
		Assert(state->counts[targetElem->depth] == 0);

		/* Create skip state before add_unique, which may free state */
		if (RPRElemCanSkip(targetElem))
		{
			skipState = nfa_state_clone(winstate, targetElem->next,
										state->counts, state->isAbsorbable);

			/*
			 * When the skip lands directly on an outer END, increment its
			 * iteration count, just as the exit path in nfa_advance_var does:
			 * a skipped iteration still ran, and that count is what the
			 * group's min check and the cycle guard's below-min fall-through
			 * both read.
			 */
			nfa_state_exit_to(winstate, skipState, targetElem->depth,
							  targetElem->next);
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
			nfa_advance_state(winstate, ctx, skipState,
							  varMatched, firstPathOnly, currentPos);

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

			/* The walk of nfa_fast_finish() stopped at the enter */
			if (ctx->matchUpdated)
			{
				if (skipState != NULL)
					nfa_state_free(winstate, skipState);
				return;
			}

			if (skipState != NULL)
				nfa_advance_state(winstate, ctx, skipState,
								  varMatched, firstPathOnly, currentPos);
		}
	}
	else
	{
		nfa_advance_state(winstate, ctx, state, varMatched, firstPathOnly,
						  currentPos);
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
				RPRVarMatch *varMatched,
				bool firstPathOnly, int64 currentPos)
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
		newState = nfa_state_clone(winstate, branchStart,
								   state->counts, state->isAbsorbable);

		/* Recursively process this branch before the next */
		nfa_advance_state(winstate, ctx, newState, varMatched, firstPathOnly,
						  currentPos);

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
				  RPRVarMatch *varMatched,
				  bool firstPathOnly, int64 currentPos)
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
	Assert(state->counts[elem->depth] == 0);

	/* Optional group: create skip path (but don't route yet) */
	if (RPRElemCanSkip(elem))
	{
		skipState = nfa_state_clone(winstate, skipIdx,
									state->counts, state->isAbsorbable);

		/*
		 * As in nfa_route_to_elem, a skip that lands directly on an outer END
		 * still counts as an iteration of that END's group.
		 */
		nfa_state_exit_to(winstate, skipState, elem->depth, skipIdx);
	}

	if (skipState != NULL && RPRElemIsReluctant(elem))
	{
		/* Reluctant: skip first (prefer fewer iterations), enter second */
		nfa_route_to_elem(winstate, ctx, skipState,
						  &elements[skipIdx], varMatched, firstPathOnly,
						  currentPos);

		/* The skip reached FIN: do not enter the group over it */
		if (ctx->matchUpdated)
		{
			nfa_state_free(winstate, state);
			return;
		}

		nfa_mark_group_entered(winstate, elem);
		state->elemIdx = elem->next;
		nfa_route_to_elem(winstate, ctx, state,
						  &elements[state->elemIdx], varMatched, firstPathOnly,
						  currentPos);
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
		state->elemIdx = elem->next;
		nfa_route_to_elem(winstate, ctx, state,
						  &elements[state->elemIdx], varMatched, firstPathOnly,
						  currentPos);

		/* Entering reached FIN: do not take the skip over it */
		if (ctx->matchUpdated)
		{
			if (skipState != NULL)
				nfa_state_free(winstate, skipState);
			return;
		}

		if (skipState != NULL)
		{
			nfa_route_to_elem(winstate, ctx, skipState,
							  &elements[skipIdx], varMatched, firstPathOnly,
							  currentPos);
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
				RPRVarMatch *varMatched,
				bool firstPathOnly, int64 currentPos)
{
	RPRPattern *pattern = winstate->rpPattern;
	RPRPatternElement *elements = pattern->elements;
	int			depth = elem->depth;
	int32		count = state->counts[depth];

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
			ffState = nfa_state_clone(winstate, state->elemIdx,
									  state->counts, state->isAbsorbable);

			/*
			 * nfa_state_exit_to()'s isAbsorbable recompute is a no-op here:
			 * EMPTY_LOOP groups are never in an absorbable region.
			 */
			nextElem = nfa_state_exit_to(winstate, ffState, depth,
										 elem->next);
		}

		/*
		 * Prepare the loop-back state.  Visited marks are deliberately left
		 * in place; see the cycle guard in nfa_advance_state.
		 */
		state->elemIdx = elem->jump;
		jumpElem = &elements[state->elemIdx];

		if (ffState != NULL && RPRElemIsEmptyPreferred(elem))
		{
			/* Body prefers empty: take the fast-forward (exit) first */
			nfa_route_to_elem(winstate, ctx, ffState, nextElem,
							  varMatched, firstPathOnly, currentPos);

			/* The fast-forward reached FIN: do not loop back over it */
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

			/* The loop-back reached FIN: do not fast-forward over it */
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

		nextElem = nfa_state_exit_to(winstate, state, depth, elem->next);

		nfa_route_to_elem(winstate, ctx, state, nextElem,
						  varMatched, firstPathOnly, currentPos);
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
		exitState = nfa_state_clone(winstate, elem->next,
									state->counts, state->isAbsorbable);
		nextElem = nfa_state_exit_to(winstate, exitState, depth, elem->next);

		/* Prepare loop state */
		state->elemIdx = elem->jump;
		jumpElem = &elements[state->elemIdx];

		if (RPRElemIsReluctant(elem))
		{
			/* Exit first (preferred for reluctant) */
			nfa_route_to_elem(winstate, ctx, exitState, nextElem,
							  varMatched, firstPathOnly, currentPos);

			/* The exit reached FIN: do not loop over it */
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

			/* The loop reached FIN: do not exit over it */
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
 * The state has consumed the previous row at this VAR, or has matched nothing
 * here yet (count 0) - decide where it goes next.
 */
static void
nfa_advance_var(WindowAggState *winstate, RPRNFAContext *ctx,
				RPRNFAState *state, RPRPatternElement *elem,
				RPRVarMatch *varMatched,
				bool firstPathOnly, int64 currentPos)
{
	int			depth = elem->depth;
	int32		count = state->counts[depth];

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
			cloneState = nfa_state_clone(winstate, elem->next,
										 state->counts, state->isAbsorbable);
			nextElem = nfa_state_exit_to(winstate, cloneState, depth,
										 elem->next);

			/* Exit first (preferred for reluctant) */
			nfa_route_to_elem(winstate, ctx, cloneState, nextElem,
							  varMatched, firstPathOnly, currentPos);

			/* The exit reached FIN: do not loop over it */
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
			cloneState = nfa_state_clone(winstate, state->elemIdx,
										 state->counts, state->isAbsorbable);

			/* Loop first (preferred for greedy) */
			nfa_append_state_unique(winstate, ctx, cloneState, varMatched,
									firstPathOnly);

			/* The walk of nfa_fast_finish() stopped at the loop */
			if (ctx->matchUpdated)
			{
				nfa_state_free(winstate, state);
				return;
			}

			/* Exit second: nfa_consume_var handles only deterministic exits */
			nextElem = nfa_state_exit_to(winstate, state, depth, elem->next);

			nfa_route_to_elem(winstate, ctx, state, nextElem,
							  varMatched, firstPathOnly, currentPos);
		}
	}
	else if (!RPRElemCanExit(elem, count))
	{
		/*
		 * Below the minimum, so exiting is illegal and matching this VAR
		 * again on the current row is the only legal continuation.
		 * counts[depth] already holds this VAR's matches so far: a state that
		 * matched on the previous row had it incremented when it consumed
		 * that row, and one that has matched nothing yet -- the initial state
		 * of a new context, or one reached from an ALT branch or a skip --
		 * arrives with 0.  Either way the state stays at this VAR and is
		 * matched against the current row.  Dropping it instead would strand
		 * every quantifier below its minimum: A{2} B would lose its state
		 * after the first A match and never complete.
		 *
		 * No clone is needed.  With a single continuation, ownership of the
		 * original passes to nfa_append_state_unique.
		 */
		nfa_append_state_unique(winstate, ctx, state, varMatched,
								firstPathOnly);
	}
	else
	{
		/* Exit only: advance to next element */
		RPRPatternElement *nextElem;

		nextElem = nfa_state_exit_to(winstate, state, depth, elem->next);

		nfa_route_to_elem(winstate, ctx, state, nextElem,
						  varMatched, firstPathOnly, currentPos);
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
				  RPRNFAState *state,
				  RPRVarMatch *varMatched,
				  bool firstPathOnly, int64 currentPos)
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

		if (RPRElemCanExit(hitElem, state->counts[hitElem->depth]))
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

			nextElem = nfa_state_exit_to(winstate, state, hitElem->depth,
										 hitElem->next);

			nfa_route_to_elem(winstate, ctx, state, nextElem,
							  varMatched, firstPathOnly, currentPos);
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
			nfa_advance_alt(winstate, ctx, state, elem,
							varMatched, firstPathOnly, currentPos);
			break;

		case RPR_VARID_BEGIN:
			nfa_advance_begin(winstate, ctx, state, elem,
							  varMatched, firstPathOnly, currentPos);
			break;

		case RPR_VARID_END:
			nfa_advance_end(winstate, ctx, state, elem,
							varMatched, firstPathOnly, currentPos);
			break;

		default:
			/* VAR element; a SEP should not land here */
			Assert(!RPRElemIsSep(elem) && RPRElemIsVar(elem));
			nfa_advance_var(winstate, ctx, state, elem,
							varMatched, firstPathOnly, currentPos);
			break;
	}
}

/*
 * nfa_step
 *
 * Take one step: advance all surviving states, which have consumed the rows
 * through currentPos, through epsilon transitions, and match every VAR
 * reached against the next row with varMatched.  A FIN reached ends the match
 * at currentPos; when states are kept, nfa_fast_finish() may end it on the
 * next row instead.  A new context's initial state has consumed nothing, so
 * its first step runs with currentPos = startPos - 1; an empty match ends
 * there.
 *
 * Processes states in order, using recursive DFS to maintain lexical order.
 */
static void
nfa_step(WindowAggState *winstate, RPRNFAContext *ctx,
		 RPRVarMatch *varMatched, int64 currentPos)
{
	RPRNFAState *states = ctx->states;
	RPRNFAState *state;

	ctx->states = NULL;			/* Will rebuild */
	winstate->nfaHashNSlots = 0;	/* search linearly while states are few */
	ctx->matchUpdated = false;

	/* Process each state in lexical order (DFS order from previous step) */
	while (states != NULL)
	{
		CHECK_FOR_INTERRUPTS();

		/* Each state's DFS expansion starts with a clear visited bitmap */
		nfa_reset_visited(winstate);

		state = states;
		states = states->next;

		/*
		 * Boundary contract: state->next is reset to NULL here, before
		 * crossing into nfa_advance_state's epsilon-expansion DFS.  The inner
		 * branches (nfa_advance_var, nfa_advance_begin/end/alt) treat
		 * state->next as already-NULL and don't reset it themselves; the
		 * other linking site is nfa_append_state_unique, which sets it when
		 * appending to ctx->states.
		 */
		state->next = NULL;

		nfa_advance_state(winstate, ctx, state, varMatched, false,
						  currentPos);

		/*
		 * Early termination: if a FIN was newly reached in this step,
		 * remaining old states have worse lexical order and can be pruned.
		 * Only check for new FIN arrivals (not ones from previous rows).
		 */
		if (ctx->matchUpdated && states != NULL)
		{
			nfa_state_free_list(winstate, states);
			break;
		}
	}

	/*
	 * States kept: the first may still end the match on this row, ahead of
	 * any FIN the step reached at a lower rank.
	 */
	if (ctx->states != NULL)
		nfa_fast_finish(winstate, ctx, currentPos + 1);
}

/*
 * nfa_first_path_reaches_var
 *
 * Whether the first path an advance takes from state surely reaches a VAR
 * before FIN.  From the state's element it follows exits into enclosing ENDs,
 * each with its iteration counted, and answers true at the first element
 * that loops first or lacks RPR_ELEM_EXIT_MAY_FIN.  An empty-loop END or a
 * non-END exit answers false.
 */
static bool
nfa_first_path_reaches_var(RPRPattern *pattern, RPRNFAState *state)
{
	RPRPatternElement *elem = &pattern->elements[state->elemIdx];
	int32		count;

	if (!RPRElemIsVar(elem) &&
		!(RPRElemIsEnd(elem) && !RPRElemCanEmptyLoop(elem)))
		return false;

	count = state->counts[elem->depth];
	for (;;)
	{
		/* The exit reaches a VAR first, and so does the loop */
		if (!RPRElemExitMayFin(elem))
			return true;

		/* The loop comes first; a body that cannot match empty has a VAR */
		if (!RPRElemCanExit(elem, count) ||
			(!RPRElemIsReluctant(elem) && RPRElemCanLoop(elem, count)))
			return true;

		/* The exit enters the enclosing END, completing its iteration */
		elem = &pattern->elements[elem->next];
		if (!RPRElemIsEnd(elem) || RPRElemCanEmptyLoop(elem))
			return false;
		count = state->counts[elem->depth];
		RPRCountIncrement(elem, count);
	}
}

/*
 * nfa_fast_finish
 *
 * Finish ctx on endPos, the row its step has just consumed, when the first
 * path the next step would take from its first state reaches FIN before any
 * VAR.  A copy of that state is advanced with firstPathOnly, so the first VAR
 * reached ends the walk unevaluated; the guards that stop the advance at FIN
 * stop it there too.  The states after the first rank lower and the step
 * that reached FIN would drop them, so nothing is lost, and the next row is
 * not read for the match.  The walk is skipped when
 * nfa_first_path_reaches_var() shows that a VAR comes first.
 */
static void
nfa_fast_finish(WindowAggState *winstate, RPRNFAContext *ctx, int64 endPos)
{
	RPRNFAState *head = ctx->states;
	RPRNFAState *prevMatched = ctx->matchedState;
	bool		stepMatched = ctx->matchUpdated;
	int64		statesTotal = winstate->nfaStatesTotalCreated;
	int64		statesMax = winstate->nfaStatesMax;
	bool		reachesVar = nfa_first_path_reaches_var(winstate->rpPattern,
														head);

	/* Assert-enabled builds walk anyway, to check the answer */
#ifndef USE_ASSERT_CHECKING
	if (reachesVar)
		return;
#endif

	/* A match the step recorded ranks below the first state */
	ctx->matchUpdated = false;

	nfa_reset_visited(winstate);
	nfa_advance_state(winstate, ctx,
					  nfa_state_clone(winstate, head->elemIdx, head->counts,
									  head->isAbsorbable),
					  NULL, true, endPos);

	/* The walk's states are not counted */
	winstate->nfaStatesTotalCreated = statesTotal;
	winstate->nfaStatesMax = statesMax;

	/* A VAR came first: nothing was recorded */
	if (ctx->matchedState == prevMatched)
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
 * ExecRPRStartContext
 *
 * Start a new match context at given position.
 * Initializes context and state absorption flags, and adds the context to
 * the tail of winstate->nfaContext list.  The initial state is left
 * unexpanded: the first ExecRPRProcessRow() for startPos steps it, or
 * ExecRPRFinalizeAllContexts() when the partition ends first.
 */
RPRNFAContext *
ExecRPRStartContext(WindowAggState *winstate, int64 startPos)
{
	RPRNFAContext *ctx;
	RPRPattern *pattern = winstate->rpPattern;

	if (winstate->rprEngine == RPR_ENGINE_PIKE)
		return ExecRPRPikeStartContext(winstate, startPos);

	ctx = nfa_context_make(winstate);
	ctx->matchStartRow = startPos;
	ctx->states = nfa_state_make(winstate); /* initial state at elem 0 */

	/*
	 * The only state so far sits on element 0, and computeAbsorbability()
	 * marks that element ABSORBABLE_BRANCH exactly when it calls the pattern
	 * absorbable, so the pattern's flag answers for the state -- as it
	 * already did for the context flags nfa_context_make() set.
	 */
	Assert(RPRElemIsAbsorbableBranch(&pattern->elements[0]) ==
		   pattern->isAbsorbable);
	ctx->states->isAbsorbable = pattern->isAbsorbable;

	ExecRPRLinkContextTail(winstate, ctx);

	return ctx;
}

/*
 * ExecRPRLinkContextTail
 *
 * Add ctx to the tail of the active context list (doubly-linked,
 * oldest-first).  matchStartRow increases along the list, so the head holds
 * the smallest -- an ordering other code relies on.  At most one context
 * starts at a row: the on-demand path in update_reduced_frame creates one
 * only where none exists.
 */
void
ExecRPRLinkContextTail(WindowAggState *winstate, RPRNFAContext *ctx)
{
	Assert(winstate->nfaContextTail == NULL ||
		   ctx->matchStartRow > winstate->nfaContextTail->matchStartRow);
	ctx->prev = winstate->nfaContextTail;
	ctx->next = NULL;
	if (winstate->nfaContextTail != NULL)
		winstate->nfaContextTail->next = ctx;
	else
		winstate->nfaContext = ctx; /* first context becomes head */
	winstate->nfaContextTail = ctx;
}

/*
 * ExecRPRMakeContext, ExecRPRPruneSkippedContexts,
 * ExecRPRInvalidateDependentVars
 *
 * Exported wrappers so the pike engine shares the context bookkeeping.
 */
RPRNFAContext *
ExecRPRMakeContext(WindowAggState *winstate)
{
	return nfa_context_make(winstate);
}

void
ExecRPRPruneSkippedContexts(WindowAggState *winstate, RPRNFAContext *ctx)
{
	nfa_prune_skipped_contexts(winstate, ctx);
}

void
ExecRPRInvalidateDependentVars(WindowAggState *winstate, RPRNFAContext *ctx,
							   int64 currentPos)
{
	nfa_invalidate_dependent_vars(winstate, ctx, currentPos);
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
	/* The pike engine keeps only liveness markers in states/matchedState */
	if (winstate->rprEngine == RPR_ENGINE_PIKE)
		ExecRPRPikeReleaseThreads(winstate, ctx);

	/* Unlink from active list first */
	nfa_unlink_context(winstate, ctx);

	/* Update statistics */
	winstate->nfaContextsActive--;

	if (ctx->states != NULL)
		nfa_state_free_list(winstate, ctx->states);
	if (ctx->matchedState != NULL)
		nfa_state_free(winstate, ctx->matchedState);

	ctx->next = winstate->nfaContextFree;
	ctx->states = NULL;
	ctx->matchStartRow = -1;
	ctx->matchEndRow = -1;
	ctx->lastProcessedRow = -1;
	ctx->matchedState = NULL;
	ctx->matchUpdated = false;
	ctx->hasAbsorbableState = false;
	ctx->allStatesAbsorbable = false;
	ctx->pikeNThreads = 0;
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
 * Process all contexts for one row:
 *   1. Step all contexts - advance the states that consumed the previous
 *      row and match the VARs reached, keeping only the ones this row matches
 *   2. Absorb redundant contexts, then merge equal states across contexts
 */
void
ExecRPRProcessRow(WindowAggState *winstate, int64 currentPos)
{
	RPRVarMatch *varMatched = winstate->nfaVarMatched;
	int64		frameOffset = -1;	/* -1 = frame runs to the partition end */

	if (winstate->rprEngine == RPR_ENGINE_PIKE)
	{
		ExecRPRPikeProcessRow(winstate, currentPos);
		return;
	}

	/*
	 * Check if we have a limited frame (ROWS ... N FOLLOWING). Each context
	 * needs its own frame end based on matchStartRow + offset.
	 */
	if (!(winstate->frameOptions & FRAMEOPTION_END_UNBOUNDED_FOLLOWING))
		frameOffset = DatumGetInt64(winstate->endOffsetValue);

	/* Allow query cancellation once per row for simple/low-state patterns */
	CHECK_FOR_INTERRUPTS();

	/*
	 * Phase 1: Step all contexts.  A FIN reached ends the match at the
	 * previous row; a fast finish ends it on this row (nfa_fast_finish).
	 */
	for (RPRNFAContext *ctx = winstate->nfaContext; ctx != NULL; ctx = ctx->next)
	{
		if (ctx->states == NULL)
			continue;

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
	}

	/*
	 * Phase 2: Absorb redundant contexts.  Every state left has consumed this
	 * row, which is when absorption compares them.  First update absorption
	 * flags that may have changed due to state removal.
	 */
	if (debug_rpr_absorb)
	{
		nfa_update_absorption_flags(winstate);
		nfa_absorb_contexts(winstate);
	}

	/*
	 * Then drop the states that an older context already holds.  Absorption
	 * goes first so that contexts it frees are never compared; the flags it
	 * reads are recomputed from what is left on the next row.
	 */
	nfa_merge_contexts(winstate);
	if (debug_rpr_dominate)
		nfa_dominate_contexts(winstate);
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

	/* Pike engine: nothing has died since the last walk */
	if (winstate->pikeProg != NULL && !winstate->nfaMaybeDead)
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
 * Partition-end classification policy: no row is left, so step every
 * context with nothing to consume.  A FIN its states can still reach is
 * recorded ending at lastPos (an A B+ match whose B+ runs to the last row
 * reaches FIN here, and a context started past the end records its empty
 * match here if the pattern can match empty), and every VAR fails, so
 * cleanup sees a uniform ctx->states == NULL across every context.  Three
 * shapes come out:
 *
 *   - Pure pursuit (matchedState == NULL): VAR states waiting for input
 *     that never arrives (e.g., A+ B mid-pattern at partition end).
 *   - Empty match (matchedState != NULL, matchEndRow < matchStartRow): FIN
 *     was reached through skips only, while VAR states may have chased a
 *     longer match (e.g., greedy A*).
 *   - Real match (matchedState != NULL, matchEndRow >= matchStartRow): a
 *     match has been recorded, possibly while VAR states were still looping
 *     for a longer one.
 *
 * Pure pursuit becomes a failure in cleanup (otherwise it lingers without
 * contributing to stats).  The other two both carry a recorded match, so
 * cleanup skips them: an empty match is a length-0 success, not a failure,
 * and update_reduced_frame registers it as such through its head-context
 * path.  They still go through the same uniform path so partition-end
 * classification stays centralized.
 */
void
ExecRPRFinalizeAllContexts(WindowAggState *winstate, int64 lastPos)
{
	RPRNFAContext *ctx;

	if (winstate->rprEngine == RPR_ENGINE_PIKE)
	{
		ExecRPRPikeFinalizeAllContexts(winstate, lastPos);
		return;
	}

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
