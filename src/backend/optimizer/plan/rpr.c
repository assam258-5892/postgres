/*-------------------------------------------------------------------------
 *
 * rpr.c
 *	  Row Pattern Recognition pattern compilation for planner
 *
 * This file contains functions for optimizing the RPR pattern parse tree and
 * compiling it to a flat element array for NFA execution by WindowAgg.
 *
 * Key components:
 *   1. Pattern Optimization: Simplifies patterns before compilation
 *      (e.g., flatten nested SEQ/ALT, merge consecutive vars)
 *   2. Pattern Compilation: Converts parse tree to flat element array for NFA
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 *
 * IDENTIFICATION
 *	  src/backend/optimizer/plan/rpr.c
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include "common/int.h"
#include "miscadmin.h"
#include "optimizer/rpr.h"
#include "port/pg_bitutils.h"

/* Forward declarations */
static int64 rprNodeRowCount(RPRPatternNode *node);
static int64 rprBodyRowCount(List *children);
static bool rprBodyHasUniformLength(List *children);
static bool rprChildrenMatchAt(List *children, int start, List *content);
static List *rprGroupContent(RPRPatternNode *group);
static bool rprNodeIsNullable(RPRPatternNode *node);
static bool rprBodyIsNullable(List *children);
static bool rprTryAddIteration(RPRPatternNode *group);
pg_nodiscard static List *flattenSeqChildren(List *children);
pg_nodiscard static List *mergeConsecutiveVars(List *children);
pg_nodiscard static List *mergeConsecutiveGroups(List *children);
pg_nodiscard static List *mergeConsecutiveAlts(List *children);
pg_nodiscard static List *mergeGroupPrefixSuffix(List *children);
static RPRPatternNode *optimizeSeqPattern(RPRPatternNode *pattern);

pg_nodiscard static List *flattenAltChildren(List *flattened, List *children);
pg_nodiscard static List *removeDuplicateAlternatives(List *children);
static RPRPatternNode *optimizeAltPattern(RPRPatternNode *pattern);

static RPRPatternNode *tryMultiplyQuantifiers(RPRPatternNode *pattern);
static RPRPatternNode *tryUnwrapGroup(RPRPatternNode *pattern);
static RPRPatternNode *optimizeGroupPattern(RPRPatternNode *pattern);

static RPRPatternNode *optimizeRPRPattern(RPRPatternNode *pattern);
static void scanRPRPatternRecursive(RPRPatternNode *node, char **varNames,
									int *numVars, int *numElements,
									RPRDepth depth);
static void scanRPRPattern(RPRPatternNode *node, char **varNames, int *numVars,
						   int *numElements);
static RPRPattern *makeRPRPattern(int numVars, int numElements,
								  char **varNamesStack);
static RPRVarId getVarIdFromPattern(RPRPattern *pat, const char *varName);
static RPRElemFlags fillRPRPatternVar(RPRPatternNode *node, RPRPattern *pat,
									  int *idx, RPRDepth depth);
static RPRElemFlags fillRPRPatternGroup(RPRPatternNode *node, RPRPattern *pat,
										int *idx, RPRDepth depth);
static RPRElemFlags fillRPRPatternAlt(RPRPatternNode *node, RPRPattern *pat,
									  int *idx, RPRDepth depth);
static RPRElemFlags fillRPRPattern(RPRPatternNode *node, RPRPattern *pat,
								   int *idx, RPRDepth depth);
static void finalizeRPRPattern(RPRPattern *result);
static void computeExitMayFin(RPRPattern *pattern);

/*
 * rprNodeRowCount
 *		Rows the node always consumes, or -1 if that varies.
 *
 * Alternatives of equal length count as fixed: they may pick different
 * variables, but never different rows.
 */
static int64
rprNodeRowCount(RPRPatternNode *node)
{
	int64		len;

	check_stack_depth();

	switch (node->nodeType)
	{
		case RPR_PATTERN_VAR:
			if (node->min != node->max)
				return -1;
			return node->min;

		case RPR_PATTERN_ALT:
			len = -1;
			foreach_node(RPRPatternNode, branch, node->children)
			{
				int64		branchLen = rprNodeRowCount(branch);

				if (branchLen < 0 || (len >= 0 && branchLen != len))
					return -1;
				len = branchLen;
			}
			return len;

		case RPR_PATTERN_SEQ:
		case RPR_PATTERN_GROUP:
			len = rprBodyRowCount(node->children);
			if (len < 0)
				return -1;
			if (node->nodeType == RPR_PATTERN_SEQ)
				return len;
			if (node->min != node->max)
				return -1;
			len *= node->min;
			/* A count this large cannot arise from real rows anyway */
			if (len >= RPR_QUANTITY_INF)
				return -1;
			return len;
	}

	pg_unreachable();
	return -1;
}

/*
 * rprBodyRowCount
 *		Rows the children always consume in sequence, or -1 if that varies.
 */
static int64
rprBodyRowCount(List *children)
{
	int64		total = 0;

	foreach_node(RPRPatternNode, child, children)
	{
		int64		len = rprNodeRowCount(child);

		if (len < 0)
			return -1;
		total += len;

		/* A count this large cannot arise from real rows anyway */
		if (total >= RPR_QUANTITY_INF)
			return -1;
	}
	return total;
}

/*
 * rprBodyHasUniformLength
 *		Do the children always consume the same number of rows?
 */
static bool
rprBodyHasUniformLength(List *children)
{
	return rprBodyRowCount(children) >= 0;
}

/*
 * rprChildrenMatchAt
 *		Do the cells of children at [start, start + list_length(content))
 *		match content element for element?
 *
 * Returns false when that range does not lie inside children, so a caller
 * walking towards either end of the list can just ask.
 */
static bool
rprChildrenMatchAt(List *children, int start, List *content)
{
	int			offset = 0;

	if (start < 0 || start + list_length(content) > list_length(children))
		return false;

	foreach_node(RPRPatternNode, want, content)
	{
		RPRPatternNode *have;

		have = list_nth_node(RPRPatternNode, children, start + offset);
		if (!equal(have, want))
			return false;
		offset++;
	}

	return true;
}

/*
 * rprGroupContent
 *		The elements a GROUP stands for, as they appear in a sequence.
 *
 * A GROUP holds a single child, and a multi-element body arrives wrapped in a
 * SEQ, so unwrap that to compare against elements of the enclosing sequence:
 * (A B)+ holds the sequence A B.
 */
static List *
rprGroupContent(RPRPatternNode *group)
{
	List	   *content = group->children;

	if (list_length(content) == 1)
	{
		RPRPatternNode *inner = linitial_node(RPRPatternNode, content);

		if (inner->nodeType == RPR_PATTERN_SEQ)
			content = inner->children;
	}

	Assert(list_length(content) > 0);
	return content;
}

/*
 * rprNodeIsNullable
 *		Can node match zero rows?
 *
 * A VAR can when its quantifier allows zero repetitions, a GROUP when it can
 * be skipped or its body can match empty, a SEQ when every child can, and an
 * ALT when any branch can.  This is the parse-tree twin of the
 * RPR_ELEM_EMPTY_LOOP flag the fill pass derives later.
 */
static bool
rprNodeIsNullable(RPRPatternNode *node)
{
	check_stack_depth();

	switch (node->nodeType)
	{
		case RPR_PATTERN_VAR:
			return node->min == 0;

		case RPR_PATTERN_GROUP:
			return node->min == 0 || rprBodyIsNullable(node->children);

		case RPR_PATTERN_SEQ:
			return rprBodyIsNullable(node->children);

		case RPR_PATTERN_ALT:
			foreach_node(RPRPatternNode, branch, node->children)
			{
				if (rprNodeIsNullable(branch))
					return true;
			}
			return false;
	}

	pg_unreachable();
	return false;
}

/*
 * rprBodyIsNullable
 *		Can children, taken in order, match zero rows?
 */
static bool
rprBodyIsNullable(List *children)
{
	foreach_node(RPRPatternNode, child, children)
	{
		if (!rprNodeIsNullable(child))
			return false;
	}
	return true;
}

/*
 * rprTryAddIteration
 *		Raise a GROUP's quantifier by one iteration, if that is representable.
 *
 * An unbounded max stands for "no limit", not a count, so it is left alone and
 * nothing can overflow.  A finite bound has to stay below RPR_QUANTITY_INF:
 * one landing on the marker would read as unbounded.  Returns false without
 * touching the node when either bound has no room.
 */
static bool
rprTryAddIteration(RPRPatternNode *group)
{
	if (group->min >= RPR_QUANTITY_INF - 1)
		return false;
	if (group->max != RPR_QUANTITY_INF &&
		group->max >= RPR_QUANTITY_INF - 1)
		return false;

	group->min += 1;
	if (group->max != RPR_QUANTITY_INF)
		group->max += 1;
	return true;
}

/*
 * flattenSeqChildren
 *		Recursively optimize children and flatten nested SEQ.
 *
 * Example:
 *   SEQ(A, SEQ(B, C)) -> SEQ(A, B, C)
 *
 * Returns a new list with optimized children, with nested SEQ children
 * flattened into the parent list.  The helpers in this file follow two
 * conventions -- this one and flattenAltChildren() build a new list, since
 * either can end up longer than what it started with, while the rest compact
 * the cells they already have -- so a caller must always assign the return
 * value.
 */
static List *
flattenSeqChildren(List *children)
{
	List	   *newChildren = NIL;

	foreach_node(RPRPatternNode, child, children)
	{
		RPRPatternNode *opt = optimizeRPRPattern(child);

		/*
		 * GROUP{1,1} should have been unwrapped by optimizeGroupPattern;
		 * tryUnwrapGroup() does so regardless of reluctance.
		 */
		Assert(!(opt->nodeType == RPR_PATTERN_GROUP &&
				 opt->min == 1 && opt->max == 1));

		if (opt->nodeType == RPR_PATTERN_SEQ)
		{
			/* Splice its children in; the nested list is not needed again */
			newChildren = list_concat(newChildren, opt->children);
			list_free(opt->children);
			opt->children = NIL;
		}
		else
		{
			newChildren = lappend(newChildren, opt);
		}
	}

	return newChildren;
}

/*
 * mergeConsecutiveVars
 *		Merge consecutive identical VAR nodes.
 *
 * Examples:
 *   A{m1,M1} A{m2,M2} -> A{m1+m2, M1+M2} where INF + x = INF.
 *
 * Only merges non-reluctant VAR nodes with the same variable name.
 */
static List *
mergeConsecutiveVars(List *children)
{
	int			writepos = 0;
	int			readpos = 0;

	while (readpos < list_length(children))
	{
		RPRPatternNode *node = list_nth_node(RPRPatternNode, children, readpos);
		int			runlen = 1;

		if (node->nodeType == RPR_PATTERN_VAR && !node->reluctant)
		{
			/* Fold the VARs that follow into node while they fit */
			while (readpos + runlen < list_length(children))
			{
				RPRPatternNode *other;
				int			newmin;
				int			newmax;

				other = list_nth_node(RPRPatternNode, children, readpos + runlen);

				if (other->nodeType != RPR_PATTERN_VAR)
					break;

				/*
				 * A greedy quantifier followed by a reluctant one over the
				 * same variable is not expressible as a single quantifier:
				 * the pair settles the first quantifier's count before the
				 * second one decides, which the standard's
				 * leftmost-choice-first rule (ISO/IEC TR 19075-5 7.2) makes
				 * observable.  Merging them would change the preferred match,
				 * so stop here.
				 */
				if (other->reluctant)
					break;

				if (strcmp(node->varName, other->varName) != 0)
					break;

				/*
				 * RPR_QUANTITY_INF means unbounded, not a count: a finite sum
				 * landing on it is representable, so reject it separately.
				 */
				if (node->max == RPR_QUANTITY_INF ||
					other->max == RPR_QUANTITY_INF)
					newmax = RPR_QUANTITY_INF;
				else if (pg_add_s32_overflow(node->max, other->max, &newmax) ||
						 newmax >= RPR_QUANTITY_INF)
					break;		/* fallback: leave the pair unmerged */

				if (pg_add_s32_overflow(node->min, other->min, &newmin) ||
					newmin >= RPR_QUANTITY_INF)
					break;		/* fallback: leave the pair unmerged */

				node->min = newmin;
				node->max = newmax;
				runlen++;
			}
		}

		/*
		 * Survivors are compacted towards the front.  writepos never passes
		 * readpos, so this cannot overwrite a cell still to be read.
		 */
		lfirst(list_nth_cell(children, writepos++)) = node;
		readpos += runlen;
	}

	return list_truncate(children, writepos);
}

/*
 * mergeConsecutiveGroups
 *		Merge consecutive identical GROUP nodes.
 *
 * Example:
 *   (A B)+ (A B)+ -> (A B){2,}
 *
 * Only merges non-reluctant GROUP nodes with identical children.
 *
 * The body must consume a fixed number of rows.  Otherwise the merge changes
 * which match is preferred: the two groups split the iterations between them,
 * and that split is a choice point the merged form does not have.  With a
 * fixed body, rows consumed rise in step with the iteration count, so both
 * forms reach the same rows in the same order; without one, they need not --
 * (A | B B)+ (A | B B)+ prefers a four-row match where (A | B B){2,} takes two.
 */
static List *
mergeConsecutiveGroups(List *children)
{
	int			writepos = 0;
	int			readpos = 0;

	while (readpos < list_length(children))
	{
		RPRPatternNode *node = list_nth_node(RPRPatternNode, children, readpos);
		int			runlen = 1;

		if (node->nodeType == RPR_PATTERN_GROUP && !node->reluctant)
		{
			/* Fold the GROUPs that follow into node while they fit */
			while (readpos + runlen < list_length(children))
			{
				RPRPatternNode *other;
				int			newmin;
				int			newmax;

				other = list_nth_node(RPRPatternNode, children, readpos + runlen);

				if (other->nodeType != RPR_PATTERN_GROUP || other->reluctant)
					break;

				if (!equal(node->children, other->children))
					break;

				/* The body must consume a fixed number of rows; see above */
				if (!rprBodyHasUniformLength(node->children))
					break;

				/*
				 * RPR_QUANTITY_INF means unbounded, not a count: a finite sum
				 * landing on it is representable, so reject it separately.
				 */
				if (node->max == RPR_QUANTITY_INF ||
					other->max == RPR_QUANTITY_INF)
					newmax = RPR_QUANTITY_INF;
				else if (pg_add_s32_overflow(node->max, other->max, &newmax) ||
						 newmax >= RPR_QUANTITY_INF)
					break;		/* fallback: leave the pair unmerged */

				if (pg_add_s32_overflow(node->min, other->min, &newmin) ||
					newmin >= RPR_QUANTITY_INF)
					break;		/* fallback: leave the pair unmerged */

				node->min = newmin;
				node->max = newmax;
				runlen++;
			}
		}

		/*
		 * Survivors are compacted towards the front.  writepos never passes
		 * readpos, so this cannot overwrite a cell still to be read.
		 */
		lfirst(list_nth_cell(children, writepos++)) = node;
		readpos += runlen;
	}

	return list_truncate(children, writepos);
}

/*
 * mergeConsecutiveAlts
 *		Merge consecutive identical ALT nodes into a GROUP.
 *
 * Example:
 *   (A | B) (A | B) (A | B) -> (A | B){3}
 *
 * After GROUP{1,1} unwrap, bare alternations like (A | B) become ALT nodes
 * in the SEQ.  This step detects consecutive identical ALT nodes and wraps
 * them in a GROUP with the appropriate quantifier.
 */
static List *
mergeConsecutiveAlts(List *children)
{
	int			writepos = 0;
	int			readpos = 0;

	while (readpos < list_length(children))
	{
		RPRPatternNode *node = list_nth_node(RPRPatternNode, children, readpos);
		int			count = 1;

		/* A quantifier never lands on an ALT, so none of these is reluctant */
		if (node->nodeType == RPR_PATTERN_ALT)
		{
			/* Count the run of ALTs identical to this one */
			while (readpos + count < list_length(children))
			{
				RPRPatternNode *other;

				other = list_nth_node(RPRPatternNode, children, readpos + count);

				if (!equal(node, other))
					break;

				count++;
			}

			if (count > 1)
			{
				/* Wrap the run into GROUP{count,count}(ALT) */
				RPRPatternNode *group = makeNode(RPRPatternNode);

				group->nodeType = RPR_PATTERN_GROUP;
				group->min = count;
				group->max = count;
				group->reluctant = false;
				group->location = -1;
				group->children = list_make1(node);
				node = group;
			}
		}

		/*
		 * Survivors are compacted towards the front.  writepos never passes
		 * readpos, so this cannot overwrite a cell still to be read.
		 */
		lfirst(list_nth_cell(children, writepos++)) = node;
		readpos += count;
	}

	return list_truncate(children, writepos);
}

/*
 * mergeGroupPrefixSuffix
 *		Merge sequence prefix/suffix into GROUP with matching children.
 *
 * When a GROUP's children appear as a prefix before and/or suffix after
 * the GROUP in a SEQ, merge them by incrementing the GROUP's quantifier.
 * This runs iteratively: A B A B (A B)+ A B -> (A B){4,}.
 *
 * Algorithm, in two passes over the whole sequence:
 *   1. PREFIX phase: for each GROUP, compare the last N survivors kept so
 *      far against the GROUP's children.  On match, drop them and increment
 *      the GROUP's min/max.  Repeat until no match.
 *   2. SUFFIX phase: for each GROUP, compare the next N elements not yet
 *      read against the GROUP's children.  On match, skip them and
 *      increment min/max.  Repeat until no match.
 *
 * Examples:
 *   A B (A B)+ -> (A B){2,}
 *   (A B)+ A B -> (A B){2,}
 *   A B (A B)+ A B -> (A B){3,}
 *
 * The two phases are not equally safe.  A prefix copy becomes the merged
 * loop's first iteration, so do not fold it when the group has min 0, a
 * finite max and content that can match empty: an empty first iteration
 * would end the merged loop (ISO/IEC 19075-5 7.2.8) where the written
 * pattern still tries the group.  See README.rpr V-3 (e).
 *
 * A suffix copy comes after the group has already decided to stop, which the
 * merged form defers until after the last iteration's own choices.  Merge a
 * suffix only when the content consumes a fixed number of rows, which leaves
 * it nothing to decide; see mergeConsecutiveGroups for why that condition is
 * the right one.
 */
static List *
mergeGroupPrefixSuffix(List *children)
{
	int			numChildren;
	int			writepos;
	int			readpos;

	/*
	 * PREFIX phase.  Every copy that sits immediately before a GROUP is
	 * folded into it, over the whole sequence, before any suffix is
	 * considered.  A copy between two GROUPs is a suffix of the one before it
	 * and a prefix of the one after, and this order hands it to the second,
	 * which is the safer of the two rules: a mandatory copy before a group
	 * already sits where the leading iterations it becomes would sit, so
	 * folding it as a prefix needs only the min-0 check in the header
	 * comment, while folding one as a suffix needs a fixed-length body.
	 *
	 * A prefix copy is one of the survivors already stored, so folding it is
	 * a step back of the write cursor.
	 */
	writepos = 0;
	numChildren = list_length(children);

	for (readpos = 0; readpos < numChildren; readpos++)
	{
		RPRPatternNode *child = list_nth_node(RPRPatternNode, children, readpos);

		if (child->nodeType == RPR_PATTERN_GROUP && !child->reluctant)
		{
			List	   *content = rprGroupContent(child);
			int			content_len = list_length(content);

			/* the min-0 check from the header comment */
			while ((child->min > 0 ||
					child->max == RPR_QUANTITY_INF ||
					!rprBodyIsNullable(content)) &&
				   rprChildrenMatchAt(children, writepos - content_len, content) &&
				   rprTryAddIteration(child))
				writepos -= content_len;
		}

		/*
		 * Survivors are compacted towards the front.  writepos never passes
		 * readpos, so this cannot overwrite a cell still to be read.
		 */
		lfirst(list_nth_cell(children, writepos++)) = child;
	}

	children = list_truncate(children, writepos);

	/*
	 * SUFFIX phase.  A suffix copy comes after the GROUP has already decided
	 * to stop, which the merged form defers until after the last iteration's
	 * own choices, so the body must consume a fixed number of rows; see
	 * above.
	 *
	 * Such a copy is still unread, so folding it is a step forward of the
	 * read cursor.
	 */
	writepos = 0;
	readpos = 0;
	numChildren = list_length(children);

	while (readpos < numChildren)
	{
		RPRPatternNode *child = list_nth_node(RPRPatternNode, children, readpos);
		int			runlen = 1;

		if (child->nodeType == RPR_PATTERN_GROUP && !child->reluctant)
		{
			List	   *content = rprGroupContent(child);
			int			content_len = list_length(content);

			while (rprBodyHasUniformLength(content) &&
				   rprChildrenMatchAt(children, readpos + runlen, content) &&
				   rprTryAddIteration(child))
				runlen += content_len;
		}

		lfirst(list_nth_cell(children, writepos++)) = child;
		readpos += runlen;
	}

	return list_truncate(children, writepos);
}

/*
 * optimizeSeqPattern
 *		Optimize SEQ pattern node.
 *
 * Optimizations, in the order they run:
 *   1. Recursively optimize the children and flatten nested SEQ
 *   2. Merge consecutive identical VAR nodes
 *   3. Merge consecutive identical GROUP nodes
 *   4. Merge consecutive identical ALT nodes into GROUP
 *   5. Merge prefix/suffix into GROUP with matching children
 *   6. Merge consecutive identical GROUP nodes once more
 *   7. Unwrap single-item SEQ
 *
 * That order carries meaning: 1 is what optimizes the children, so every pass
 * after it sees a flat list of finished nodes, and 6 runs for the reason
 * given there.
 */
static RPRPatternNode *
optimizeSeqPattern(RPRPatternNode *pattern)
{
	pattern->children = flattenSeqChildren(pattern->children);
	pattern->children = mergeConsecutiveVars(pattern->children);
	pattern->children = mergeConsecutiveGroups(pattern->children);
	pattern->children = mergeConsecutiveAlts(pattern->children);
	pattern->children = mergeGroupPrefixSuffix(pattern->children);

	/*
	 * Two identical GROUPs can end up next to each other with nothing having
	 * put them side by side: the ALT merge wraps a run into a GROUP that may
	 * land beside an identical one, and folding a prefix or a suffix away can
	 * close the gap between two.  So the GROUP merge gets a second look.  One
	 * is enough: it only drops elements and raises quantifiers, so it creates
	 * no copy for the prefix/suffix pass to fold in turn.
	 */
	pattern->children = mergeConsecutiveGroups(pattern->children);

	/* Unwrap single-item SEQ: SEQ[A] -> A */
	if (list_length(pattern->children) == 1)
		return (RPRPatternNode *) linitial(pattern->children);

	return pattern;
}

/*
 * flattenAltChildren
 *		Recursively optimize children and flatten nested ALT nodes.
 *
 * Example:
 *   (A | (B | C)) -> (A | B | C)
 *
 * Splices each nested ALT's children into the parent list at the position the
 * ALT occupied, so the flattened alternatives keep their place.  A nested
 * alternation (which can only sit inside parentheses) is descended into
 * rather than optimized on its own, so the caller removes duplicates once
 * over the whole flattened list instead of once per nesting level.  Like
 * flattenSeqChildren(), this pass can end up longer than what it started
 * with, so it builds a new list; the caller passes NIL as flattened and must
 * assign the result.
 */
static List *
flattenAltChildren(List *flattened, List *children)
{
	check_stack_depth();

	foreach_node(RPRPatternNode, child, children)
	{
		RPRPatternNode *inner = child;
		RPRPatternNode *opt;

		/* GROUP{1,1} is always unwrapped, so look through it */
		while (inner->nodeType == RPR_PATTERN_GROUP &&
			   inner->min == 1 && inner->max == 1)
			inner = linitial_node(RPRPatternNode, inner->children);

		if (inner->nodeType == RPR_PATTERN_ALT)
		{
			flattened = flattenAltChildren(flattened, inner->children);
			continue;
		}

		opt = optimizeRPRPattern(child);

		/* Only a nested ALT optimizes to an ALT; those are handled above */
		Assert(opt->nodeType != RPR_PATTERN_ALT);
		flattened = lappend(flattened, opt);
	}

	return flattened;
}

/*
 * removeDuplicateAlternatives
 *		Remove duplicate alternatives from a list.
 *
 * Examples:
 *   (A | B | A) -> (A | B)
 *   (X | Y | X | Z | Y) -> (X | Y | Z)
 *
 * Keeps the first of each and compacts the survivors towards the front of the
 * list it was given, so the caller must assign the truncated result.
 */
static List *
removeDuplicateAlternatives(List *children)
{
	int			writepos = 0;

	for (int readpos = 0; readpos < list_length(children); readpos++)
	{
		RPRPatternNode *node = list_nth_node(RPRPatternNode, children, readpos);
		bool		isDuplicate = false;

		/* Each branch is compared with every survivor before it */
		CHECK_FOR_INTERRUPTS();

		/*
		 * Survivors are compacted towards the front, so those already kept
		 * are the cells below writepos.  writepos never passes readpos, so
		 * the store below cannot overwrite a cell still to be read.
		 */
		for (int keptpos = 0; keptpos < writepos; keptpos++)
		{
			if (equal(list_nth_node(RPRPatternNode, children, keptpos),
					  node))
			{
				isDuplicate = true;
				break;
			}
		}

		if (!isDuplicate)
			lfirst(list_nth_cell(children, writepos++)) = node;
	}

	return list_truncate(children, writepos);
}

/*
 * optimizeAltPattern
 *		Optimize ALT pattern node.
 *
 * Optimizations:
 *   1. Flatten nested ALT
 *   2. Remove duplicate alternatives
 *   3. Unwrap single-item ALT
 */
static RPRPatternNode *
optimizeAltPattern(RPRPatternNode *pattern)
{
	/* Recursively optimize children and flatten nested ALT */
	pattern->children = flattenAltChildren(NIL, pattern->children);

	/* Remove duplicate alternatives */
	pattern->children = removeDuplicateAlternatives(pattern->children);

	/* Unwrap single-item ALT: ALT[A] -> A */
	if (list_length(pattern->children) == 1)
		return (RPRPatternNode *) linitial(pattern->children);

	return pattern;
}

/*
 * tryMultiplyQuantifiers
 *		Try to flatten (child{p,q}){m,n} into child{p*m, q*n}.
 *
 * Below, p,q are the child's {min,max} and m,n the outer {min,max}.
 *
 * Flattening is valid only when the repetition counts the nested quantifiers
 * can produce form exactly the contiguous interval [p*m, q*n].  For an outer
 * iteration count t (m <= t <= n) the child contributes any count in
 * [t*p, t*q], and t = 0 contributes {0}.  The union of those intervals is
 * contiguous, hence flattenable, when:
 *
 *   - m == n: a single outer count, so the result is just [m*p, m*q]; or
 *   - p == 0: every interval starts at 0, so they all overlap; or
 *   - consecutive intervals touch and the zero case (if any) connects:
 *       p <= Max(m,1)*(q-p) + 1   (touch; trivially true if q is unbounded)
 *       and (m >= 1 or p <= 1)    (when m == 0, {0} must reach [p,q])
 *
 * Otherwise gaps appear and the pattern is left unflattened: (A{2}){2,3}
 * yields {4,6} (not 4..6), and (A{2,})* yields {0} UNION [2,INF) (not
 * [0,INF), so A* would wrongly admit a single A).
 *
 * Contiguity settles the set of counts, not which count is preferred, so a
 * further condition is needed; see the comment on safe below.
 *
 * Returns the child node with multiplied quantifiers if successful,
 * otherwise returns the original pattern unchanged.
 */
static RPRPatternNode *
tryMultiplyQuantifiers(RPRPatternNode *pattern)
{
	RPRPatternNode *child;
	bool		safe;
	int32		newmin;
	int32		newmax;

	/* Parser always creates GROUP with exactly one child */
	Assert(list_length(pattern->children) == 1);

	if (pattern->reluctant)
		return pattern;

	child = (RPRPatternNode *) linitial(pattern->children);

	if ((child->nodeType != RPR_PATTERN_VAR &&
		 child->nodeType != RPR_PATTERN_GROUP) ||
		child->reluctant)
		return pattern;

	/*
	 * Flattening erases the outer block boundaries, so how the child's
	 * iterations split across blocks must not matter.  A fixed-length body
	 * ensures that -- splits with the same total span the same rows -- as
	 * does an exact child quantifier, which admits only one split.  Otherwise
	 * preferment shifts: ((A | B B){1,2}){2} would become (A | B B){2,4},
	 * which stops at two A's where the nested form prefers A (B B) A A.
	 *
	 * A VAR child has no body to measure, and its own quantifier already
	 * settles this, so the test applies to a GROUP child only.
	 */
	if (child->min != child->max &&
		child->nodeType == RPR_PATTERN_GROUP &&
		!rprBodyHasUniformLength(child->children))
		return pattern;

	/*
	 * Decide whether the achievable counts form one contiguous interval.  The
	 * child quantifier is {child->min, child->max} and the outer one is
	 * {pattern->min, pattern->max}; either max may be RPR_QUANTITY_INF.
	 */
	if (pattern->min == pattern->max || child->min == 0)
		safe = true;
	else
	{
		bool		touch;
		bool		zero_ok;
		bool		order_ok;

		/*
		 * Consecutive intervals [t*min, t*max] and [(t+1)*min, (t+1)*max]
		 * touch when (t+1)*min <= t*max + 1, i.e. min <= t*(max-min) + 1.
		 * This is tightest at the smallest t in play, Max(pattern->min, 1).
		 * An unbounded child->max makes every interval reach INF, so they
		 * always touch.
		 */
		if (child->max == RPR_QUANTITY_INF)
			touch = true;
		else
			touch = ((int64) child->min <=
					 (int64) Max(pattern->min, 1) * (child->max - child->min) + 1);

		/*
		 * A skippable outer (min 0) also needs {0} adjacent to the child
		 * range.
		 */
		zero_ok = (pattern->min >= 1 || child->min <= 1);

		/*
		 * Contiguity is necessary but not sufficient: the flattened form must
		 * prefer the same match too.  The nested form settles the first
		 * iteration's count before iterating again, so it stops early when
		 * the tail cannot reach the child's lower bound -- (A{2,3}){1,2}
		 * prefers three rows where the flattened A{2,6} takes four.  Only a
		 * bounded lower bound >= 2 can be undershot.
		 */
		order_ok = (child->min <= 1 || child->max == RPR_QUANTITY_INF);

		safe = touch && zero_ok && order_ok;
	}

	if (!safe)
		return pattern;

	/* Flatten the child quantifier, declining the rewrite if it does not fit */
	if (pg_mul_s32_overflow(pattern->min, child->min, &newmin) ||
		newmin >= RPR_QUANTITY_INF)
		return pattern;

	/*
	 * RPR_QUANTITY_INF means unbounded, not a count: a finite product landing
	 * on it is representable, so reject it separately.
	 */
	if (pattern->max == RPR_QUANTITY_INF || child->max == RPR_QUANTITY_INF)
		newmax = RPR_QUANTITY_INF;
	else if (pg_mul_s32_overflow(pattern->max, child->max, &newmax) ||
			 newmax >= RPR_QUANTITY_INF)
		return pattern;

	child->min = newmin;
	child->max = newmax;
	return child;
}

/*
 * tryUnwrapGroup
 *		Try to unwrap GROUP{1,1} node.
 *
 * Examples:
 *   (A){1,1}   -> A
 *   (A B){1,1} -> SEQ(A, B)  (unwraps the inner SEQ)
 *   (A)?       -> A?         (propagate quantifier to single VAR child)
 *   (A)+?      -> A+?        (propagate quantifier including reluctant)
 *
 * If GROUP has min=1, max=1, return the child directly (reluctant on
 * {1,1} is meaningless).  If GROUP has a single VAR child with default
 * quantifier {1,1}, propagate the GROUP's quantifier to the child and
 * unwrap.  Otherwise returns the pattern unchanged.
 *
 * Note: Parser always creates GROUP with exactly one child via list_make1().
 */
static RPRPatternNode *
tryUnwrapGroup(RPRPatternNode *pattern)
{
	RPRPatternNode *child;

	/* Parser always creates GROUP with single child */
	Assert(list_length(pattern->children) == 1);

	child = (RPRPatternNode *) linitial(pattern->children);

	/* GROUP{1,1}: unwrap directly (reluctant on {1,1} is meaningless) */
	if (pattern->min == 1 && pattern->max == 1)
		return child;

	/*
	 * Single VAR child with default {1,1}: propagate GROUP's quantifier to
	 * the child and unwrap.  E.g., (A)?? -> A??, (A)+? -> A+?
	 */
	if (child->nodeType == RPR_PATTERN_VAR &&
		child->min == 1 && child->max == 1)
	{
		child->min = pattern->min;
		child->max = pattern->max;
		child->reluctant = pattern->reluctant;
		return child;
	}

	return pattern;
}

/*
 * optimizeGroupPattern
 *		Optimize GROUP pattern node.
 *
 * Optimizations:
 *   1. Quantifier multiplication: (A{m}){n} -> A{m*n}
 *   2. Unwrap GROUP{1,1}
 */
static RPRPatternNode *
optimizeGroupPattern(RPRPatternNode *pattern)
{
	ListCell   *lc;
	RPRPatternNode *result;

	/* Recursively optimize children */
	foreach(lc, pattern->children)
	{
		lfirst(lc) = optimizeRPRPattern((RPRPatternNode *) lfirst(lc));
	}

	/* Try quantifier multiplication */
	result = tryMultiplyQuantifiers(pattern);
	if (result != pattern)
		return result;

	/* Try unwrapping GROUP{1,1} */
	return tryUnwrapGroup(pattern);
}

/*
 * optimizeRPRPattern
 *		Optimize RPRPatternNode tree (dispatcher).
 *
 * Dispatches to type-specific optimization functions.
 * Returns the optimized pattern (may be a different node).
 */
static RPRPatternNode *
optimizeRPRPattern(RPRPatternNode *pattern)
{
	RPRPatternNode *result = pattern;

	/* Pattern nodes from parser are never NULL */
	Assert(pattern != NULL);

	check_stack_depth();
	CHECK_FOR_INTERRUPTS();

	/*
	 * A fixed count leaves reluctance nothing to decide.  Drop it here: the
	 * merge and multiplication rewrites below decline a reluctant node, so
	 * {n,n}? would otherwise miss what {n,n} gets.
	 */
	if (pattern->min == pattern->max)
		pattern->reluctant = false;

	switch (pattern->nodeType)
	{
		case RPR_PATTERN_VAR:
			break;
		case RPR_PATTERN_SEQ:
			result = optimizeSeqPattern(pattern);
			break;
		case RPR_PATTERN_ALT:
			result = optimizeAltPattern(pattern);
			break;
		case RPR_PATTERN_GROUP:
			result = optimizeGroupPattern(pattern);
			break;
	}

	/* The post-passes above rescan the whole subtree on the way back up */
	CHECK_FOR_INTERRUPTS();

	/* Again: a rewrite may have produced a fixed count of its own */
	if (result->min == result->max)
		result->reluctant = false;

	return result;
}

/*
 * scanRPRPatternRecursive
 *		Recursively scan pattern parse tree (pass 1 internal).
 *
 * Collects unique variable names and counts elements while tracking depth.
 * Variables from DEFINE clause are already in varNames; this adds any
 * additional variables found in the pattern.
 */
static void
scanRPRPatternRecursive(RPRPatternNode *node, char **varNames, int *numVars,
						int *numElements, RPRDepth depth)
{
	int			i;

	/* Pattern nodes from parser are never NULL */
	Assert(node != NULL);

	check_stack_depth();
	CHECK_FOR_INTERRUPTS();

	/*
	 * Parse analysis made this test on the pattern as written and
	 * optimization never deepens one, so this only keeps RPRDepth from
	 * wrapping.
	 */
	if (depth >= RPR_DEPTH_MAX)
		elog(ERROR, "pattern nesting depth %d exceeds maximum %d",
			 depth, RPR_DEPTH_MAX - 1);

	switch (node->nodeType)
	{
		case RPR_PATTERN_VAR:
			/* Count element */
			(*numElements)++;

			/* Collect variable name if not already present */
			for (i = 0; i < *numVars; i++)
			{
				if (strcmp(varNames[i], node->varName) == 0)
					return;		/* Already have this variable */
			}

			/*
			 * Variable not in DEFINE clause - this is valid per ISO/IEC
			 * 19075-5 Feature R020.  Such variables are implicitly TRUE. Add
			 * to varNames so they get a varId >= the number of DEFINE clause
			 * expressions, which executor treats as TRUE.
			 */
			Assert(*numVars <= RPR_VARID_MAX);
			varNames[(*numVars)++] = node->varName;
			break;

		case RPR_PATTERN_SEQ:
			/* Sequence: just recurse into children */
			foreach_node(RPRPatternNode, child, node->children)
			{
				scanRPRPatternRecursive(child, varNames,
										numVars, numElements, depth);
			}
			break;

		case RPR_PATTERN_GROUP:

			/*
			 * Add BEGIN element if group has non-trivial quantifier (not
			 * {1,1})
			 */
			if (node->min != 1 || node->max != 1)
				(*numElements)++;

			/* Recurse into children at increased depth */
			foreach_node(RPRPatternNode, child, node->children)
			{
				scanRPRPatternRecursive(child, varNames,
										numVars, numElements, depth + 1);
			}

			/* Add END element if group has non-trivial quantifier (not {1,1}) */
			if (node->min != 1 || node->max != 1)
				(*numElements)++;
			break;

		case RPR_PATTERN_ALT:
			/* Count ALT start element */
			(*numElements)++;

			/* Recurse into branches at the same depth */
			foreach_node(RPRPatternNode, child, node->children)
			{
				/* Each branch is terminated by a SEP branch-separator marker */
				(*numElements)++;
				scanRPRPatternRecursive(child, varNames,
										numVars, numElements, depth);
			}
			break;
	}
}

/*
 * scanRPRPattern
 *		Scan pattern parse tree (pass 1 entry point).
 *
 * Collects unique variable names (appending to those from DEFINE clause),
 * counts total elements (including FIN marker), and checks nesting depth.
 * Reports error if element count exceeds RPR_ELEMIDX_MAX.
 */
static void
scanRPRPattern(RPRPatternNode *node, char **varNames, int *numVars,
			   int *numElements)
{
	*numElements = 0;

	scanRPRPatternRecursive(node, varNames, numVars, numElements, 0);

	(*numElements)++;			/* +1 for FIN marker */

	if (*numElements > RPR_ELEMIDX_MAX)
		ereport(ERROR,
				errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				errmsg("pattern too complex"),
				errdetail("Pattern has %d elements, maximum is %d.",
						  *numElements, RPR_ELEMIDX_MAX));
}

/*
 * makeRPRPattern
 *		Allocate and initialize RPRPattern structure.
 *
 * Creates the pattern structure, copies variable names, and allocates
 * the elements array. The elements array is zero-initialized.
 */
static RPRPattern *
makeRPRPattern(int numVars, int numElements, char **varNamesStack)
{
	RPRPattern *result;
	int			i;

	result = makeNode(RPRPattern);
	result->numVars = numVars;
	result->numElements = numElements;

	/* Copy varNames (pattern must have at least one variable) */
	Assert(numVars > 0);
	result->varNames = palloc_array(char *, numVars);
	for (i = 0; i < numVars; i++)
		result->varNames[i] = pstrdup(varNamesStack[i]);

	/* Allocate elements array (zero-init for reserved fields) */
	Assert(numElements >= 2);
	result->elements = palloc0_array(RPRPatternElement, numElements);

	return result;
}

/*
 * getVarIdFromPattern
 *		Get variable ID for a variable name from RPRPattern.
 *
 * Returns the index of the variable in the varNames array.
 */
static RPRVarId
getVarIdFromPattern(RPRPattern *pat, const char *varName)
{
	for (int i = 0; i < pat->numVars; i++)
	{
		if (strcmp(pat->varNames[i], varName) == 0)
			return (RPRVarId) i;
	}

	/* Should not happen - variable should already be collected */
	elog(ERROR, "pattern variable \"%s\" not found", varName);
	pg_unreachable();
}

/*
 * fillRPRPatternVar
 *		Fill a VAR pattern element.
 *
 * Returns the empty-match flags for this VAR: RPR_ELEM_EMPTY_LOOP when it is
 * nullable (min 0, can match zero rows), plus RPR_ELEM_EMPTY_PREFERRED when its
 * preferred derivation is the empty one.  A bare variable consumes a row; only
 * a reluctant quantifier that may take zero repetitions prefers to skip it.
 */
static RPRElemFlags
fillRPRPatternVar(RPRPatternNode *node, RPRPattern *pat, int *idx, RPRDepth depth)
{
	RPRPatternElement *elem = &pat->elements[*idx];
	RPRElemFlags flags = 0;

	memset(elem, 0, sizeof(RPRPatternElement));
	elem->varId = getVarIdFromPattern(pat, node->varName);
	elem->depth = depth;
	elem->min = node->min;
	elem->max = node->max;
	Assert(elem->min >= 0 && elem->min < RPR_QUANTITY_INF &&
		   elem->max >= 1 && elem->min <= elem->max);
	elem->next = RPR_ELEMIDX_INVALID;
	elem->jump = RPR_ELEMIDX_INVALID;
	if (node->reluctant)
		elem->flags |= RPR_ELEM_RELUCTANT;
	(*idx)++;

	if (node->min == 0)
	{
		/* nullable; a reluctant quantifier also prefers the empty match */
		flags |= RPR_ELEM_EMPTY_LOOP;
		if (node->reluctant)
			flags |= RPR_ELEM_EMPTY_PREFERRED;
	}
	return flags;
}

/*
 * fillRPRPatternGroup
 *		Fill a GROUP pattern and its children.
 *
 * Creates elements for group content at increased depth, plus BEGIN/END
 * marker pair if the group has a non-trivial quantifier (not {1,1}).
 *
 * Element layout for (A B){2,3}:
 *
 *   [BEGIN]  [A]  [B]  [END]  [next element...]
 *     |       ^           | |       ^
 *     |       +-- jump ---+ +-next--+ (END.jump: loop back to first child)
 *     +------- jump ------^           (BEGIN.jump: this group's END)
 *
 * BEGIN.jump points at the group's own END, so either marker finds the other
 * in one step.  The skip path taken when min == 0 leaves through END.next
 * without arriving at the END: a count is only tested there, so a BEGIN
 * never takes the skip for reaching max.  END.jump points to the first child
 * (loop-back path).
 * BEGIN.next and END.next are set later by finalizeRPRPattern().
 *
 * Returns the group's empty-match flags.  RPR_ELEM_EMPTY_LOOP is set when the
 * group is nullable -- its min is 0 (can be skipped entirely) or its body is
 * nullable (every path through the body can match zero rows).
 * RPR_ELEM_EMPTY_PREFERRED is set when the group's preferred derivation is
 * empty: a reluctant min-0 group prefers to take no iteration, and otherwise
 * the group follows its body.  The END element inherits the body's bits.
 */
static RPRElemFlags
fillRPRPatternGroup(RPRPatternNode *node, RPRPattern *pat, int *idx, RPRDepth depth)
{
	int			groupStartIdx = *idx;
	int			beginIdx = -1;
	RPRElemFlags bodyFlags = RPR_ELEM_EMPTY_LOOP | RPR_ELEM_EMPTY_PREFERRED;
	RPRElemFlags result;

	/* Add BEGIN marker if group has non-trivial quantifier (not {1,1}) */
	if (node->min != 1 || node->max != 1)
	{
		RPRPatternElement *elem = &pat->elements[*idx];

		beginIdx = *idx;
		memset(elem, 0, sizeof(RPRPatternElement));
		elem->varId = RPR_VARID_BEGIN;
		elem->depth = depth;
		elem->min = node->min;
		elem->max = node->max;
		Assert(elem->min >= 0 && elem->min < RPR_QUANTITY_INF &&
			   elem->max >= 1 && elem->min <= elem->max);
		elem->next = RPR_ELEMIDX_INVALID;	/* set by finalize */
		elem->jump = RPR_ELEMIDX_INVALID;	/* set after END */
		if (node->reluctant)
			elem->flags |= RPR_ELEM_RELUCTANT;
		(*idx)++;
		groupStartIdx = *idx;	/* children start after BEGIN */
	}

	/* A concatenation is nullable / empty-preferred iff every child is (AND) */
	foreach_node(RPRPatternNode, child, node->children)
		bodyFlags &= fillRPRPattern(child, pat, idx, depth + 1);

	/* Add group end marker if group has non-trivial quantifier (not {1,1}) */
	if (node->min != 1 || node->max != 1)
	{
		RPRPatternElement *beginElem = &pat->elements[beginIdx];
		RPRPatternElement *endElem = &pat->elements[*idx];

		memset(endElem, 0, sizeof(RPRPatternElement));
		endElem->varId = RPR_VARID_END;
		endElem->depth = depth;
		endElem->min = node->min;
		endElem->max = node->max;
		Assert(endElem->min >= 0 && endElem->min < RPR_QUANTITY_INF &&
			   endElem->max >= 1 && endElem->min <= endElem->max);
		endElem->next = RPR_ELEMIDX_INVALID;
		endElem->jump = groupStartIdx;	/* loop to first child */
		if (node->reluctant)
			endElem->flags |= RPR_ELEM_RELUCTANT;

		/* The END carries the body's bits, not the group's; see README V-6 */
		endElem->flags |= bodyFlags;

		/* Set BEGIN's link to its END (next is set by finalize) */
		beginElem->jump = *idx;

		(*idx)++;
	}

	result = bodyFlags;
	if (node->min == 0)
	{
		/* skippable entirely; if reluctant, the group prefers to skip */
		result |= RPR_ELEM_EMPTY_LOOP;
		if (node->reluctant)
			result |= RPR_ELEM_EMPTY_PREFERRED;
	}
	return result;
}

/*
 * fillRPRPatternAlt
 *		Fill an ALT pattern and its alternatives.
 *
 * Creates the ALT marker and fills each alternative at the ALT's own depth,
 * terminating every alternative (including the last) with a SEP
 * branch-separator marker.  The branch link runs from ALT through the SEP
 * chain, never through the branch content: a branch's first element may
 * itself be a group BEGIN, whose jump is that group's END.
 *
 *   ALT.next  -> first branch content      SEP.next -> next branch content
 *   ALT.jump  -> first SEP                            (post-ALT on the last)
 *   SEP.jump  -> next SEP (-1 on the last)
 *
 * SEP is a marker, never a state: each branch's tail is redirected past the
 * alternation.  A branch-terminal group's BEGIN skip needs no redirect of its
 * own, since it leaves through the group's END, which is that branch's tail.
 *
 * Returns the alternation's empty-match flags.  RPR_ELEM_EMPTY_LOOP is set if
 * any branch is nullable (OR: one nullable branch suffices).
 * RPR_ELEM_EMPTY_PREFERRED follows the first branch alone: lexicographic order
 * makes it the preferred one, so whether the later branches prefer empty does
 * not matter.
 */
static RPRElemFlags
fillRPRPatternAlt(RPRPatternNode *node, RPRPattern *pat, int *idx, RPRDepth depth)
{
	ListCell   *lc;
	ListCell   *lc2;
	RPRPatternElement *elem;
	int			altIdx = *idx;
	List	   *altBranchStarts = NIL;
	List	   *altEndPositions = NIL;
	int			afterAltIdx;
	RPRElemFlags altFlags = 0;	/* OR of branch EMPTY_LOOP bits */
	RPRElemFlags firstFlags = 0;	/* first branch's flags (for
									 * EMPTY_PREFERRED) */
	bool		firstBranch = true;

	/* Add alternation start marker */
	elem = &pat->elements[*idx];
	memset(elem, 0, sizeof(RPRPatternElement));
	elem->varId = RPR_VARID_ALT;
	elem->depth = depth;
	elem->min = 1;
	elem->max = 1;
	elem->next = RPR_ELEMIDX_INVALID;
	elem->jump = RPR_ELEMIDX_INVALID;
	(*idx)++;

	/* ALT enters the first branch's content (the contiguous next element) */
	pat->elements[altIdx].next = *idx;

	/* Fill each alternative, terminated by a SEP branch-separator marker */
	foreach_node(RPRPatternNode, alt, node->children)
	{
		int			branchStart = *idx;
		RPRPatternElement *sep;
		RPRElemFlags branchFlags;

		altBranchStarts = lappend_int(altBranchStarts, branchStart);
		branchFlags = fillRPRPattern(alt, pat, idx, depth);

		/* nullable if ANY branch is; empty-preferred per the FIRST branch */
		altFlags |= (branchFlags & RPR_ELEM_EMPTY_LOOP);
		if (firstBranch)
		{
			firstFlags = branchFlags;
			firstBranch = false;
		}
		altEndPositions = lappend_int(altEndPositions, *idx - 1);

		/* SEP terminates this branch, so it sits at branch end + 1 */
		sep = &pat->elements[*idx];
		memset(sep, 0, sizeof(RPRPatternElement));
		sep->varId = RPR_VARID_SEP;
		sep->depth = depth;
		sep->min = 1;
		sep->max = 1;
		sep->next = RPR_ELEMIDX_INVALID;
		sep->jump = RPR_ELEMIDX_INVALID;
		(*idx)++;
	}

	afterAltIdx = *idx;

	/* ALT reaches the first branch's terminating SEP */
	pat->elements[altIdx].jump = linitial_int(altEndPositions) + 1;

	/*
	 * Wire the SEP chain, and redirect each branch's exits past the
	 * alternation.
	 */
	forboth(lc, altBranchStarts, lc2, altEndPositions)
	{
		int			branchStart = lfirst_int(lc);
		int			endPos = lfirst_int(lc2);
		int			sepIdx = endPos + 1;
		ListCell   *nextEnd = lnext(altEndPositions, lc2);
		int			elemIdx;

		/* SEP.jump -> next SEP; SEP.next -> next branch content */
		if (nextEnd != NULL)
		{
			pat->elements[sepIdx].jump = lfirst_int(nextEnd) + 1;
			pat->elements[sepIdx].next = lfirst_int(lnext(altBranchStarts, lc));
		}
		else
		{
			pat->elements[sepIdx].jump = RPR_ELEMIDX_INVALID;
			pat->elements[sepIdx].next = afterAltIdx;
		}

		/*
		 * Redirect the branch's fall-through exit to after the alternation.
		 * The natural exit is the element past the branch content, which is
		 * this branch's SEP; a simple tail leaves next unset (finalize would
		 * fall it through to the SEP), while an inner ALT already set next to
		 * that position.
		 */
		if (pat->elements[endPos].next != RPR_ELEMIDX_INVALID)
		{
			int			oldTarget = pat->elements[endPos].next;

			for (elemIdx = branchStart; elemIdx <= endPos; elemIdx++)
			{
				if (pat->elements[elemIdx].next == oldTarget)
					pat->elements[elemIdx].next = afterAltIdx;
			}
		}
		else
		{
			pat->elements[endPos].next = afterAltIdx;
		}

	}

	list_free(altBranchStarts);
	list_free(altEndPositions);

	return altFlags | (firstFlags & RPR_ELEM_EMPTY_PREFERRED);
}

/*
 * fillRPRPattern
 *		Fill pattern elements array from parse tree (pass 2).
 *
 * Recursively traverses the parse tree and populates pre-allocated elements
 * array.
 * Dispatches to type-specific fill functions.
 *
 * Returns the pattern's empty-match flags (RPR_ELEM_EMPTY_LOOP for nullable,
 * RPR_ELEM_EMPTY_PREFERRED for empty-preferred).  For a SEQ, a concatenation is
 * nullable / empty-preferred only when every child is, so the children's flags
 * are AND-ed together.
 */
static RPRElemFlags
fillRPRPattern(RPRPatternNode *node, RPRPattern *pat, int *idx, RPRDepth depth)
{
	/* Pattern nodes from parser are never NULL */
	Assert(node != NULL);

	check_stack_depth();

	switch (node->nodeType)
	{
		case RPR_PATTERN_SEQ:
			{
				RPRElemFlags flags = RPR_ELEM_EMPTY_LOOP | RPR_ELEM_EMPTY_PREFERRED;

				foreach_node(RPRPatternNode, child, node->children)
					flags &= fillRPRPattern(child, pat, idx, depth);
				return flags;
			}

		case RPR_PATTERN_VAR:
			return fillRPRPatternVar(node, pat, idx, depth);

		case RPR_PATTERN_GROUP:
			return fillRPRPatternGroup(node, pat, idx, depth);

		case RPR_PATTERN_ALT:
			return fillRPRPatternAlt(node, pat, idx, depth);
	}

	pg_unreachable();
	return 0;
}

/*
 * finalizeRPRPattern
 *		Finalize pattern structure after filling elements.
 *
 * This performs:
 *   1. Set up next pointers for sequential flow
 *   2. Add FIN marker at the end
 */
static void
finalizeRPRPattern(RPRPattern *result)
{
	int			finIdx = result->numElements - 1;
	int			i;
	RPRPatternElement *finElem;

	/* Set up next pointers for elements that don't have one */
	for (i = 0; i < finIdx; i++)
	{
		RPRPatternElement *elem = &result->elements[i];

		if (elem->next == RPR_ELEMIDX_INVALID)
			elem->next = (i < finIdx - 1) ? i + 1 : finIdx;

		/* Verify quantifier range is valid */
		Assert(elem->min >= 0 && elem->min < RPR_QUANTITY_INF &&
			   elem->max >= 1 && elem->min <= elem->max);
	}

	/* Add FIN marker at the end */
	finElem = &result->elements[finIdx];
	memset(finElem, 0, sizeof(RPRPatternElement));
	finElem->varId = RPR_VARID_FIN;
	finElem->depth = 0;
	finElem->min = 1;
	finElem->max = 1;
	finElem->next = RPR_ELEMIDX_INVALID;
	finElem->jump = RPR_ELEMIDX_INVALID;
}

/*
 * RPRDivisorInit
 *		Set up div to divide by d >= 1.
 */
static void
RPRDivisorInit(RPRDivisor *div, int64 d)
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
 * RPRStateBases
 *		Number the NFA states of a compiled pattern.
 *
 * A state sits on one element and carries the counts of that element and of
 * the groups enclosing it.  Each element owns a contiguous block of numbers,
 * one per combination of those counts, mixed-radix with the outermost group
 * most significant and the element's own count least: a state's number is
 * base(e) + ((c0 * R1 + c1) * ... ) * R(e) + own count, where c0 is the
 * outermost group's count, c1 that of the next group in, R1 its radix, and R
 * is RPRElemRadix().  The elements are laid out in pre-order with each
 * group's body at the group's depth plus one, so a stack of radix products
 * indexed by depth covers the enclosing groups.
 *
 * Sets each element's base and radix and returns the total number of states,
 * raising an error if that overflows int64.
 */
static int64
RPRStateBases(RPRPattern *pattern)
{
	int64		prod[RPR_DEPTH_MAX + 1];
	int64		total = 0;

	prod[0] = 1;
	for (int i = 0; i < pattern->numElements; i++)
	{
		RPRPatternElement *elem = &pattern->elements[i];
		int64		radix = RPRElemRadix(elem);
		int64		size;

		/* prod[] is set at this depth: only a BEGIN's body goes deeper */
		Assert(elem->depth == 0 ||
			   (i > 0 && elem->depth <= elem[-1].depth +
				(RPRElemIsBegin(&elem[-1]) ? 1 : 0)));

		if (pg_mul_s64_overflow(prod[elem->depth], radix, &size))
			goto overflow;
		elem->base = total;
		RPRDivisorInit(&elem->radix, radix);
		if (pg_add_s64_overflow(total, size, &total))
			goto overflow;

		/* A group's body counts the group as its innermost enclosing one */
		if (RPRElemIsBegin(elem))
		{
			Assert(elem->depth < RPR_DEPTH_MAX);
			prod[elem->depth + 1] = size;
		}
	}

	return total;

overflow:
	ereport(ERROR,
			errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
			errmsg("pattern too complex"),
			errdetail("The quantifier bounds of the pattern yield more than %lld states.",
					  (long long) PG_INT64_MAX));
	return 0;					/* keep compiler quiet */
}

/*
 * computeExitMayFin
 *		Set RPR_ELEM_EXIT_MAY_FIN on each VAR and END whose exit may reach
 *		FIN before any VAR on the first path a step takes from there.
 *
 * The first path takes the preferred choice at each element: a reluctant
 * optional VAR or group is skipped, an ALT takes its first branch.  An
 * unbounded greedy END that cannot loop empty loops first for every count,
 * so its body reaches a VAR.  A bounded or reluctant END is assumed to exit,
 * and an empty-loop END answers "may".  The path only moves forward, so one
 * backward pass computes mayFin[] for every element from its successors.
 *
 * nfa_first_path_reaches_var() reads the flag so that the fast finish of
 * nfa_fast_finish() can skip its walk.
 */
static void
computeExitMayFin(RPRPattern *pattern)
{
	bool	   *mayFin = palloc_array(bool, pattern->numElements);

	for (int i = pattern->numElements - 1; i >= 0; i--)
	{
		RPRPatternElement *elem = &pattern->elements[i];

		if (RPRElemIsFin(elem))
		{
			mayFin[i] = true;
			continue;
		}

		Assert(elem->next > i);

		if (RPRElemIsVar(elem))
			mayFin[i] = RPRElemCanSkip(elem) && RPRElemIsReluctant(elem) &&
				mayFin[elem->next];
		else if (RPRElemIsAlt(elem))
			mayFin[i] = mayFin[elem->next];
		else if (RPRElemIsBegin(elem))
		{
			if (RPRElemCanSkip(elem) && RPRElemIsReluctant(elem))
				mayFin[i] = mayFin[pattern->elements[elem->jump].next];
			else
				mayFin[i] = mayFin[elem->next];
		}
		else if (RPRElemIsEnd(elem))
		{
			if (RPRElemCanEmptyLoop(elem))
				mayFin[i] = true;
			else if (RPRElemIsUnbounded(elem) && !RPRElemIsReluctant(elem))
				mayFin[i] = false;
			else
				mayFin[i] = mayFin[elem->next];
		}
		else
		{
			/* No link leads to a SEP once the pattern is finalized */
			Assert(RPRElemIsSep(elem));
			mayFin[i] = true;
		}

		if ((RPRElemIsVar(elem) || RPRElemIsEnd(elem)) && mayFin[elem->next])
			elem->flags |= RPR_ELEM_EXIT_MAY_FIN;
	}

	pfree(mayFin);
}

/*
 * isDominanceQuantifier
 *		Can dominance compare this quantifier's count?
 */
static bool
isDominanceQuantifier(RPRPatternElement *elem)
{
	return RPRElemIsUnbounded(elem) && elem->min >= 2;
}

/*
 * groupHoldsEmptyLoop
 *		Does the group at BEGIN b hold a group that can loop on an empty body?
 */
static bool
groupHoldsEmptyLoop(RPRPattern *pattern, int b)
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
 * computeDominance
 *		Find the count of each VAR that dominance compares, and report whether
 *		any VAR has one.
 *
 * It is the VAR's own count when the VAR is unbounded with min >= 2, else
 * that of the innermost enclosing such group, provided no group that can
 * loop on an empty body encloses the VAR inside it or sits inside it.  With
 * a lower min there is nothing to compare; an empty body would let the
 * iterations differ in ways the count does not show.
 *
 * Sets domWeight and domRadix, the place value and radix of that count's
 * digit in the state number; see "Dominance" in execRPR.c.
 */
static bool
computeDominance(RPRPattern *pattern)
{
	RPRPatternElement *elements = pattern->elements;
	int			groups[RPR_DEPTH_MAX + 1];	/* BEGIN of the body at a depth */
	int64		prod[RPR_DEPTH_MAX + 1];	/* as in RPRStateBases() */
	bool		any = false;

	prod[0] = 1;
	for (int i = 0; i < pattern->numElements; i++)
	{
		RPRPatternElement *elem = &elements[i];

		if (RPRElemIsBegin(elem))
		{
			groups[elem->depth + 1] = i;
			prod[elem->depth + 1] = prod[elem->depth] * elem->radix.d;
			continue;
		}
		if (!RPRElemIsVar(elem))
			continue;

		if (isDominanceQuantifier(elem))
		{
			RPRDivisorInit(&elem->domWeight, 1);
			RPRDivisorInit(&elem->domRadix, elem->radix.d);
			any = true;
			continue;
		}

		for (int d = elem->depth; d > 0; d--)
		{
			int			b = groups[d];

			if (RPRElemCanEmptyLoop(&elements[elements[b].jump]))
				break;
			if (isDominanceQuantifier(&elements[b]) &&
				!groupHoldsEmptyLoop(pattern, b))
			{
				/* The digits below the group's: inner groups and the VAR */
				RPRDivisorInit(&elem->domWeight,
							   prod[elem->depth] / prod[d] * elem->radix.d);
				RPRDivisorInit(&elem->domRadix, elements[b].radix.d);
				any = true;
				break;
			}
		}
	}
	return any;
}

/*
 * buildRPRPattern
 *		Compile pattern parse tree to flat bytecode array.
 *
 * Compilation phases:
 *   1. Optimize parse tree (flatten, merge, deduplicate)
 *   2. Scan: collect variables, count elements (pass 1)
 *   3. Allocate result structure
 *   4. Fill elements from parse tree (pass 2)
 *   5. Finalize pattern structure, then number the states and find the
 *      counts dominance compares
 *
 * Called from createplan.c during plan creation.
 */
RPRPattern *
buildRPRPattern(RPRPatternNode *pattern, List *defineClause,
				RPSkipTo rpSkipTo, int frameOptions,
				bool hasMatchStartDependent)
{
	RPRPattern *result;
	RPRPatternNode *optimized;
	char	   *varNamesStack[RPR_VARID_MAX + 1];
	int			numVars;
	int			numElements;
	int			idx;

	/* Caller must check for NULL pattern before calling */
	Assert(pattern != NULL);
	/* RPR is ROWS-only: transformRPR() rejects RANGE/GROUPS up front */
	Assert(frameOptions & FRAMEOPTION_ROWS);

	/* Optimize the pattern tree */
	optimized = optimizeRPRPattern(copyObject(pattern));

	numVars = 0;

	/*
	 * Populate varNamesStack with the DEFINE variable names in DEFINE order.
	 * This ensures varId == defineClause index, eliminating runtime mapping.
	 */
	foreach_node(TargetEntry, te, defineClause)
	{
		/* Parser always assigns a name to each DEFINE entry */
		Assert(te->resname != NULL);

		varNamesStack[numVars++] = te->resname;
	}

	/* Scan pattern: collect variables, count elements, validate limits */
	scanRPRPattern(optimized, varNamesStack, &numVars, &numElements);

	/*
	 * numVars may reach RPR_VARID_MAX + 1 (valid varIds are 0 ..
	 * RPR_VARID_MAX)
	 */
	Assert(numVars <= RPR_VARID_MAX + 1);

	/* Allocate result structure */
	result = makeRPRPattern(numVars, numElements, varNamesStack);

	/* Fill elements (pass 2) */
	idx = 0;
	fillRPRPattern(optimized, result, &idx, 0);

	/* Finalize: set up next pointers, flags, and add FIN marker */
	finalizeRPRPattern(result);

	/* Mark the elements whose exit may reach FIN first */
	computeExitMayFin(result);

	/* Number the states, rejecting bounds that overflow the numbering */
	result->numStates = RPRStateBases(result);

	result->isMergeable = (rpSkipTo == ST_PAST_LAST_ROW &&
						   (frameOptions & FRAMEOPTION_END_UNBOUNDED_FOLLOWING) &&
						   !hasMatchStartDependent);

	/* Dominance rests on the same conditions */
	result->hasDominance = result->isMergeable && computeDominance(result);

	return result;
}
