/*-------------------------------------------------------------------------
 *
 * rpr.h
 *	  Row Pattern Recognition pattern compilation for planner
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * src/include/optimizer/rpr.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef RPR_H
#define RPR_H

#include "nodes/parsenodes.h"
#include "nodes/plannodes.h"
#include "nodes/primnodes.h"

/* Limits and special values */
/*
 * Maximum pattern variable ID.  Pattern variables occupy varId 0 to
 * RPR_VARID_MAX inclusive (240 distinct variables); any varId with the high
 * nibble set (0xF0 to 0xFF) is reserved for control elements.  Reserving the
 * whole high nibble, rather than just the values currently in use, leaves
 * room for future control elements; this range can only be narrowed safely
 * before release.
 */
#define RPR_VARID_MAX		0xEF	/* pattern variables are 0 to 0xEF */

#define RPR_ELEMIDX_MAX		PG_INT16_MAX	/* max pattern elements */
#define RPR_ELEMIDX_INVALID	((RPRElemIdx) -1)	/* invalid index */
#define RPR_DEPTH_MAX		PG_UINT8_MAX	/* 255 levels fit RPRDepth; depth
											 * is 0-based, so the deepest
											 * permitted nesting is 254 */

/* Reserved control-element varIds (high nibble 0xF; 0xF0-0xFA spare) */
#define RPR_VARID_BEGIN		((RPRVarId) 0xFB)	/* group begin */
#define RPR_VARID_END		((RPRVarId) 0xFC)	/* group end */
#define RPR_VARID_ALT		((RPRVarId) 0xFD)	/* alternation start */
#define RPR_VARID_SEP		((RPRVarId) 0xFE)	/* alternation branch
												 * separator */
#define RPR_VARID_FIN		((RPRVarId) 0xFF)	/* pattern finish */

/* Element flags */
#define RPR_ELEM_RELUCTANT			0x01	/* reluctant (non-greedy)
											 * quantifier */
#define RPR_ELEM_EMPTY_LOOP			0x02	/* END: group body can produce
											 * empty match */
#define RPR_ELEM_EMPTY_PREFERRED	0x04	/* END: group body prefers the
											 * empty match */
/*
 * END: for every derivation of the group body that consumes rows there is
 * a derivation with the same row -> variable mapping that ranks above the
 * body's top empty derivation (a greedy body of optional elements, for
 * instance).  Implies RPR_ELEM_EMPTY_LOOP and excludes
 * RPR_ELEM_EMPTY_PREFERRED.  nfa_expand() uses it to leave the
 * group as soon as an iteration below the lower bound comes out empty; see
 * the cycle guard there for why that preserves the preferred match.
 */
#define RPR_ELEM_EMPTY_LAST			0x08
/*
 * ALT, BEGIN, END or min-0 VAR with two or more incoming epsilon edges.  An
 * expansion can reach such an element more than once with the same counts;
 * see nfa_join_seen() in execRPR.c.  Set by markRPRPatternJoins().
 */
#define RPR_ELEM_JOIN				0x10
/* VAR or END: the first path from its exit may reach FIN before a VAR */
#define RPR_ELEM_EXIT_MAY_FIN		0x20

/* Accessor macros for RPRPatternElement */
#define RPRElemIsReluctant(e)			(((e)->flags & RPR_ELEM_RELUCTANT) != 0)
#define RPRElemCanEmptyLoop(e)			(((e)->flags & RPR_ELEM_EMPTY_LOOP) != 0)
#define RPRElemIsEmptyPreferred(e)		(((e)->flags & RPR_ELEM_EMPTY_PREFERRED) != 0)
#define RPRElemIsEmptyLast(e)			(((e)->flags & RPR_ELEM_EMPTY_LAST) != 0)
#define RPRElemIsJoin(e)				(((e)->flags & RPR_ELEM_JOIN) != 0)
#define RPRElemExitMayFin(e)			(((e)->flags & RPR_ELEM_EXIT_MAY_FIN) != 0)
#define RPRElemIsVar(e)			((e)->varId <= RPR_VARID_MAX)
#define RPRElemIsBegin(e)		((e)->varId == RPR_VARID_BEGIN)
#define RPRElemIsEnd(e)			((e)->varId == RPR_VARID_END)
#define RPRElemIsAlt(e)			((e)->varId == RPR_VARID_ALT)
#define RPRElemIsSep(e)			((e)->varId == RPR_VARID_SEP)
#define RPRElemIsFin(e)			((e)->varId == RPR_VARID_FIN)
#define RPRElemCanSkip(e)		((e)->min == 0)
#define RPRElemIsUnbounded(e)	((e)->max == RPR_QUANTITY_INF)
/*
 * Quantifier tests.  An unbounded quantifier's count stops at Max(min, 1)
 * (see RPRCountIncrement() below), but at or above min neither test depends
 * on the value.
 */
#define RPRElemCanLoop(e, count)	\
	(RPRElemIsUnbounded(e) || (count) < (e)->max)
#define RPRElemCanExit(e, count)	((count) >= (e)->min)
/* Whether count has stayed inside the bound, not whether it may grow */
#define RPRElemWithinMax(e, count)	\
	(RPRElemIsUnbounded(e) || (count) <= (e)->max)

/*
 * Count one more iteration of e.
 *
 * A bounded quantifier's count never passes max, since the element has to
 * exit there (callers assert RPRElemWithinMax), so it cannot overflow.  An
 * unbounded quantifier's count stops at Max(min, 1).  Above min neither
 * RPRElemCanLoop() nor RPRElemCanExit() depends on the value, so two states
 * that differ only there have the same future; stopping the count there
 * gives them the same state number (see "State sets" in execRPR.c).  The
 * floor of 1 keeps a min-0 group's "entered, nothing completed yet" apart
 * from "completed an iteration", and a VAR that has matched apart from a
 * fresh arrival.
 */
#define RPRCountIncrement(e, count)	\
	do { \
		if (!RPRElemIsUnbounded(e) || (count) < Max((e)->min, 1)) \
			(count)++; \
	} while (0)

/*
 * Number of values e's own count can hold: 0 through max, or through
 * Max(min, 1) where RPRCountIncrement() stops an unbounded count.  ALT, SEP
 * and FIN keep no count.
 */
#define RPRElemRadix(e)	\
	((RPRElemIsVar(e) || RPRElemIsBegin(e) || RPRElemIsEnd(e)) ? \
	 (int64) (RPRElemIsUnbounded(e) ? Max((e)->min, 1) : (e)->max) + 1 : \
	 (int64) 1)

extern int64 RPRStateBases(const RPRPattern *pattern, int64 *bases);
extern RPRPattern *buildRPRPattern(RPRPatternNode *pattern, List *defineClause,
								   RPSkipTo rpSkipTo, int frameOptions,
								   bool hasMatchStartDependent);

#endif							/* RPR_H */
