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

#include "common/hashfn.h"
#include "common/int.h"
#include "executor/execRPR.h"
#include "miscadmin.h"
#include "nodes/bitmapset.h"
#include "optimizer/rpr.h"
#include "utils/memutils.h"

/* Flat bitmap cleared through the list of words it touched */
typedef struct RPRPikeBits
{
	bitmapword *words;
	int32	   *touched;
	int32		ntouched;
} RPRPikeBits;

/*
 * Map from a key to a 32-bit value, for programs too large for arrays
 * indexed by pc: an array of page pointers, each page allocated zeroed on
 * first use.  An absent key reads as zero, as in the per-pc arrays.
 */
#define PIKE_PAGE_SHIFT	12
#define PIKE_PAGE_SIZE	(1 << PIKE_PAGE_SHIFT)

typedef struct PikeMap
{
	uint32	  **pages;
	Size		npages;
	MemoryContext cxt;
} PikeMap;

/* Largest key space a map covers; beyond it the memo is keyed by pc */
#define PIKE_MAP_KEYS	((uint64) 1 << 31)

/* Above this many words, per-pc arrays become maps */
#define PIKE_DENSE_MAX	(1 << 16)

typedef struct RPRPikeProgram
{
	uint32	   *blocks;			/* stored blocks of words */
	int32	   *arrays;			/* stored index arrays */
	int32		levels;			/* array levels above the blocks */
	int32		root;
	int32		cacheBlk;		/* pc >> RPR_PIKE_BLOCK_BITS of cacheBase */
	uint32	   *cacheBase;
	int32		numInsts;		/* program length in words */
	bool		useMap;			/* per-pc state in maps, not arrays */
	PikeMap		visitMap;
	PikeMap		parkMap;
	PikeMap		mergeMap;
	PikeMap		ffMap;
	int32		denseCap;
	int32		numVarInsts;	/* capacity of every thread list */
	int32		numLoops;		/* nullable groups (distinct END elements) */
	RPRPikePc	startPc;
	bool		mergeEnabled;	/* cross-context pc merge allowed */

	/* closure scratch, executor lifetime */
	bitmapword *marks;			/* numLoops bits */
	int32		markWords;
	bool		marksDirty;		/* some mark set since last clear */
	uint32	   *visitedVer;		/* [numInsts] memo stamp, or [numInsts <<
								 * numLoops] when markKeyed */
	uint32		curVer;
	bool		markKeyed;		/* memo keyed by (pc, marks): shared across
								 * sources, so marks do not bump curVer */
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
	RPRPikePc  *domBest;		/* [numDomClasses] highest pc held */

	/* debug_rpr_pike_bitmap: bitmaps in place of stamps and sparse/dense */
	bool		useBits;
	RPRPikeBits visitBits;		/* replaces visitedVer */
	RPRPikeBits parkBits;		/* replaces the sparse lookup */
	RPRPikeBits mergeBits;		/* replaces mergeStamp */

	/* debug_rpr_pike_park_merge: merge against older contexts when parking */
	bool		parkMerge;		/* set while a lazy row step runs */
	int32		parkMerged;		/* threads merged in the current context */

	/* lazy advance: test each VAR reached against the current row */
	bool		lazyEval;
	bool		lazyAllFalse;	/* no current row: partition or frame end */
	bool		firstPathOnly;	/* fast finish: stop at the first VAR */
	int8	   *ffResult;		/* [numInsts] first path from pc: 0 unknown,
								 * 1 reaches MATCH, 2 does not */
	RPRVarMatch *lazyVars;
} RPRPikeProgram;

bool		debug_rpr_pike_lazy = true;
bool		debug_rpr_pike_fastfin = true;
bool		debug_rpr_pike_bitmap = false;
bool		debug_rpr_pike_park_merge = true;

/* Never dereferenced; only its address marks a context live or matched */
RPRNFAState RPRPikeLiveMarker;

static void
pikemap_init(PikeMap *m, MemoryContext cxt, uint64 nkeys)
{
	m->cxt = cxt;
	m->npages = (Size) ((nkeys + PIKE_PAGE_SIZE - 1) >> PIKE_PAGE_SHIFT);
	m->pages = MemoryContextAllocExtended(cxt, sizeof(uint32 *) * m->npages,
										  MCXT_ALLOC_HUGE | MCXT_ALLOC_ZERO);
}

static void
pikemap_reset(PikeMap *m)
{
	for (Size i = 0; i < m->npages; i++)
		if (m->pages[i] != NULL)
			memset(m->pages[i], 0, sizeof(uint32) * PIKE_PAGE_SIZE);
}

/* Value slot of key; NULL when its page is absent and !insert */
static inline uint32 *
pikemap_slot_inline(PikeMap *m, uint64 key, bool insert)
{
	uint32	  **pg = &m->pages[key >> PIKE_PAGE_SHIFT];

	Assert((key >> PIKE_PAGE_SHIFT) < m->npages);
	if (unlikely(*pg == NULL))
	{
		if (!insert)
			return NULL;
		*pg = MemoryContextAllocZero(m->cxt, sizeof(uint32) * PIKE_PAGE_SIZE);
	}
	return &(*pg)[key & (PIKE_PAGE_SIZE - 1)];
}

/* Out of line for the helpers the per-pc array path shares */
static pg_noinline uint32 *
pikemap_slot(PikeMap *m, uint64 key, bool insert)
{
	return pikemap_slot_inline(m, key, insert);
}

/* Stored offset of block number blk, by walking the arrays */
static uint32 *
pike_block_walk(RPRPikeProgram *p, int32 blk)
{
	int32		idx = p->root;

	for (int l = p->levels; l > 0; l--)
		idx = p->arrays[(Size) idx * RPR_PIKE_BLOCK +
						((blk >> (RPR_PIKE_BLOCK_BITS * (l - 1))) &
						 (RPR_PIKE_BLOCK - 1))];
	return &p->blocks[(Size) idx * RPR_PIKE_BLOCK];
}

/* The word at pc */
static inline uint32
pike_word(RPRPikeProgram *p, RPRPikePc pc)
{
	int32		blk;

	Assert(pc >= 0 && pc < p->numInsts);

	blk = pc >> RPR_PIKE_BLOCK_BITS;
	if (blk != p->cacheBlk)
	{
		p->cacheBlk = blk;
		p->cacheBase = pike_block_walk(p, blk);
	}
	return p->cacheBase[pc & (RPR_PIKE_BLOCK - 1)];
}

/* Sign-extend the low bits of v */
static inline int32
pike_sext(uint32 v, int bits)
{
	return (int32) (v << (32 - bits)) >> (32 - bits);
}


/* Target held by operand word v, found at o: the target pc itself */
static inline RPRPikePc
pike_indirect(RPRPikePc o, uint32 v)
{
	return (RPRPikePc) v;
}

#define PIKE_CODE(w)		((w) & 0xF)
#define PIKE_VAR_ID(w)		((RPRVarId) (((w) >> 4) & 0xFF))
#define PIKE_VAR_CLASS(w)	((w) >> 16)

#define PIKE_WORDNUM(x)	((x) / BITS_PER_BITMAPWORD)
#define PIKE_BITNUM(x)	((x) % BITS_PER_BITMAPWORD)

static void
pike_bits_init(RPRPikeBits *b, Size nbits)
{
	Size		nwords = PIKE_WORDNUM(Max(nbits, 1) - 1) + 1;

	b->words = palloc0(sizeof(bitmapword) * nwords);
	b->touched = palloc(sizeof(int32) * nwords);
	b->ntouched = 0;
}

static inline bool
pike_bits_test(RPRPikeBits *b, Size i)
{
	return (b->words[PIKE_WORDNUM(i)] &
			((bitmapword) 1 << PIKE_BITNUM(i))) != 0;
}

static inline void
pike_bits_set(RPRPikeBits *b, Size i)
{
	Size		w = PIKE_WORDNUM(i);

	if (b->words[w] == 0)
		b->touched[b->ntouched++] = (int32) w;
	b->words[w] |= ((bitmapword) 1 << PIKE_BITNUM(i));
}

static inline void
pike_bits_clear(RPRPikeBits *b)
{
	for (int32 i = 0; i < b->ntouched; i++)
		b->words[b->touched[i]] = 0;
	b->ntouched = 0;
}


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
	p->blocks = pattern->pikeBlocks;
	p->arrays = pattern->pikeArrays;
	p->levels = pattern->pikeLevels;
	p->root = pattern->pikeRoot;
	p->cacheBlk = -1;
	p->numInsts = pattern->numPikeInsts;
	p->useMap = p->numInsts > PIKE_DENSE_MAX;
	p->numVarInsts = pattern->numPikeVarInsts;
	p->numLoops = pattern->numPikeLoops;
	p->startPc = pattern->pikeStartPc;
	p->mergeEnabled = pattern->pikeMergeEnabled;

	p->markWords = PIKE_WORDNUM(Max(p->numLoops, 1) - 1) + 1;
	p->marks = palloc0(sizeof(bitmapword) * p->markWords);
	p->marksDirty = false;

	/*
	 * With few nullable loops, key the memo by (pc, marks).  A later arrival
	 * at the same pc with the same marks has the same future and a lower
	 * priority, so it may stop there whatever source it came from.
	 */
	if (p->useMap)
		p->markKeyed = p->numLoops <= 8 &&
			((uint64) p->numInsts << p->numLoops) <= PIKE_MAP_KEYS;
	else
		p->markKeyed = p->numLoops <= 8 &&
			((int64) p->numInsts << p->numLoops) <= (1 << 22);
	p->curVer = 1;
	p->stackCap = Min(p->numInsts + 1, 1024);
	p->stack = palloc(sizeof(RPRPikePc) * p->stackCap);
	p->denseCap = Max(Min(p->numVarInsts, 1024), 1);
	p->dense = palloc(sizeof(RPRPikePc) * p->denseCap);
	p->ndense = 0;
	p->curMergeStamp = 0;
	p->numDomClasses = pattern->numPikeDomClasses;
	p->domStamp = palloc0(sizeof(uint32) * Max(p->numDomClasses, 1));
	p->domBest = palloc0(sizeof(RPRPikePc) * Max(p->numDomClasses, 1));
	if (p->useMap)
	{
		pikemap_init(&p->visitMap, CurrentMemoryContext,
					 p->markKeyed ? ((uint64) p->numInsts << p->numLoops) :
					 (uint64) p->numInsts);
		pikemap_init(&p->parkMap, CurrentMemoryContext, p->numInsts);
		pikemap_init(&p->mergeMap, CurrentMemoryContext, p->numInsts);
		pikemap_init(&p->ffMap, CurrentMemoryContext, p->numInsts);
	}
	else
	{
		p->visitedVer = palloc0(sizeof(uint32) *
								(p->markKeyed ? ((Size) p->numInsts << p->numLoops) :
								 (Size) p->numInsts));
		p->sparse = palloc0(sizeof(int32) * p->numInsts);
		p->mergeStamp = palloc0(sizeof(uint32) * p->numInsts);
		p->ffResult = palloc0(sizeof(int8) * p->numInsts);
	}

	p->useBits = debug_rpr_pike_bitmap && !p->useMap;
	if (p->useBits)
	{
		pike_bits_init(&p->visitBits,
					   p->markKeyed ? ((Size) p->numInsts << p->numLoops) :
					   (Size) p->numInsts);
		pike_bits_init(&p->parkBits, p->numInsts);
		pike_bits_init(&p->mergeBits, p->numInsts);
	}

	MemoryContextSwitchTo(oldcxt);

	winstate->pikeProg = p;
}


/***********************************************************************
 * Runtime
 ***********************************************************************/

static inline void
pike_bump_version(RPRPikeProgram *p)
{
	if (p->useBits)
	{
		pike_bits_clear(&p->visitBits);
		return;
	}
	if (++p->curVer == 0)
	{
		if (p->useMap)
			pikemap_reset(&p->visitMap);
		else
			memset(p->visitedVer, 0, sizeof(uint32) *
				   (p->markKeyed ? ((Size) p->numInsts << p->numLoops) :
					(Size) p->numInsts));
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
		if (!p->markKeyed)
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
	if (!p->markKeyed)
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
static bool
pike_parked(RPRPikeProgram *p, RPRPikePc pc)
{
	if (p->useBits)
		return pike_bits_test(&p->parkBits, pc);
	if (p->useMap)
	{
		uint32	   *s = pikemap_slot(&p->parkMap, (uint64) pc, false);

		return s != NULL && *s < (uint32) p->ndense && p->dense[*s] == pc;
	}
	return p->sparse[pc] < p->ndense && p->dense[p->sparse[pc]] == pc;
}

static bool
pike_merge_held(RPRPikeProgram *p, RPRPikePc pc)
{
	if (p->useBits)
		return pike_bits_test(&p->mergeBits, pc);
	if (p->useMap)
	{
		uint32	   *s = pikemap_slot(&p->mergeMap, (uint64) pc, false);

		return s != NULL && *s == p->curMergeStamp;
	}
	return p->mergeStamp[pc] == p->curMergeStamp;
}

static void
pike_merge_hold(RPRPikeProgram *p, RPRPikePc pc)
{
	if (p->useBits)
		pike_bits_set(&p->mergeBits, pc);
	else if (p->useMap)
		*pikemap_slot(&p->mergeMap, (uint64) pc, true) = p->curMergeStamp;
	else
		p->mergeStamp[pc] = p->curMergeStamp;
}

/* Record a held VAR's dominance rank (its pc) for its class */
static void
pike_dom_hold(RPRPikeProgram *p, RPRPikePc pc)
{
	uint32		cls = PIKE_VAR_CLASS(pike_word(p, pc));

	if (cls == RPR_PIKE_NOCLASS)
		return;
	if (p->domStamp[cls] != p->curMergeStamp)
	{
		p->domStamp[cls] = p->curMergeStamp;
		p->domBest[cls] = pc;
	}
	else
		p->domBest[cls] = Max(p->domBest[cls], pc);
}

/* Is pc held by an older context, or a later copy of its loop? */
static inline bool
pike_dominated_w(RPRPikeProgram *p, RPRPikePc pc, uint32 w)
{
	uint32		cls;

	if (pike_merge_held(p, pc))
		return true;
	cls = PIKE_VAR_CLASS(w);
	return cls != RPR_PIKE_NOCLASS &&
		p->domStamp[cls] == p->curMergeStamp && p->domBest[cls] >= pc;
}

static bool
pike_dominated(RPRPikeProgram *p, RPRPikePc pc)
{
	return pike_dominated_w(p, pc, pike_word(p, pc));
}

/* Start a new merge stamp; on wraparound clear the old ones */
static void
pike_merge_newstamp(RPRPikeProgram *p)
{
	if (p->useBits)
		pike_bits_clear(&p->mergeBits);
	if (++p->curMergeStamp == 0)
	{
		if (p->useMap)
			pikemap_reset(&p->mergeMap);
		else if (!p->useBits)
			memset(p->mergeStamp, 0, sizeof(uint32) * p->numInsts);
		memset(p->domStamp, 0, sizeof(uint32) * Max(p->numDomClasses, 1));
		p->curMergeStamp = 1;
	}
}

/* Park the VAR word w found at pc */
static void
pike_park(WindowAggState *winstate, RPRPikeProgram *p, RPRPikePc pc,
		  uint32 w)
{
	if (pike_parked(p, pc))
	{
		winstate->nfaStatesMerged++;
		return;
	}

	/* an older context of this row holds the pc or dominates it */
	if (p->parkMerge)
	{
		if (pike_dominated_w(p, pc, w))
		{
			winstate->nfaStatesCrossMerged++;
			p->parkMerged++;
			return;
		}
	}

	if (p->lazyEval &&
		(p->lazyAllFalse ||
		 !ExecRPREvalVar(winstate, PIKE_VAR_ID(w), p->lazyVars)))
		return;

	if (p->ndense == p->denseCap)
	{
		p->denseCap *= 2;
		p->dense = repalloc_huge(p->dense, sizeof(RPRPikePc) * p->denseCap);
	}
	if (p->useBits)
		pike_bits_set(&p->parkBits, pc);
	else if (p->useMap)
		*pikemap_slot(&p->parkMap, (uint64) pc, true) = (uint32) p->ndense;
	else
		p->sparse[pc] = p->ndense;
	p->dense[p->ndense++] = pc;

	winstate->nfaStatesActive++;
	winstate->nfaStatesTotalCreated++;
	winstate->nfaStatesMax = Max(winstate->nfaStatesMax,
								 winstate->nfaStatesActive);
}

/* pike_park for a program whose per-pc state is in maps */
static inline void
pike_park_map(WindowAggState *winstate, RPRPikeProgram *p, RPRPikePc pc,
			  uint32 w)
{
	uint32	   *s = pikemap_slot_inline(&p->parkMap, (uint64) pc, true);

	if (*s < (uint32) p->ndense && p->dense[*s] == pc)
	{
		winstate->nfaStatesMerged++;
		return;
	}

	/* an older context of this row holds the pc or dominates it */
	if (p->parkMerge)
	{
		uint32	   *m = pikemap_slot_inline(&p->mergeMap, (uint64) pc, false);
		uint32		cls;

		cls = PIKE_VAR_CLASS(w);
		if ((m != NULL && *m == p->curMergeStamp) ||
			(cls != RPR_PIKE_NOCLASS &&
			 p->domStamp[cls] == p->curMergeStamp && p->domBest[cls] >= pc))
		{
			winstate->nfaStatesCrossMerged++;
			p->parkMerged++;
			return;
		}
	}

	if (p->lazyEval &&
		(p->lazyAllFalse ||
		 !ExecRPREvalVar(winstate, PIKE_VAR_ID(w), p->lazyVars)))
		return;

	if (p->ndense == p->denseCap)
	{
		p->denseCap *= 2;
		p->dense = repalloc_huge(p->dense, sizeof(RPRPikePc) * p->denseCap);
	}
	*s = (uint32) p->ndense;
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
/*
 * pike_closure_fast
 *		pike_closure for the common case, where the memo is an array.
 *		The hot state lives in locals; the marks and the memo version are
 *		reloaded only after a mark changes them.
 */
static void
pike_closure_fast(WindowAggState *winstate, RPRPikeProgram *p,
				  RPRNFAContext *ctx, RPRPikePc pc0, int64 currentPos)
{
	const uint32 *blkWords = p->cacheBase;	/* words of block curBlk */
	int32		curBlk = p->cacheBlk;
	uint32	   *visited = p->visitedVer;
	const int	shift = p->markKeyed ? p->numLoops : 0;
	const bitmapword mask = p->markKeyed ? ~(bitmapword) 0 : 0;
	bitmapword	m0 = p->marks[0] & mask;
	uint32		ver = p->curVer;
	RPRPikePc  *stack = p->stack;
	int			cap = p->stackCap;
	int			sp = 0;
	uint32		iter = p->iterCount;

#define PIKE_PUSH(v) \
	do { \
		if (unlikely(sp == cap)) \
		{ \
			p->stackCap = cap * 2; \
			p->stack = repalloc(p->stack, sizeof(RPRPikePc) * p->stackCap); \
			stack = p->stack; \
			cap = p->stackCap; \
		} \
		stack[sp++] = (v); \
	} while (0)
#define PIKE_FETCH(pcv) \
	(unlikely(((pcv) >> RPR_PIKE_BLOCK_BITS) != curBlk) ? \
	 (curBlk = (pcv) >> RPR_PIKE_BLOCK_BITS, \
	  blkWords = pike_block_walk(p, curBlk), \
	  blkWords[(pcv) & (RPR_PIKE_BLOCK - 1)]) : \
	 blkWords[(pcv) & (RPR_PIKE_BLOCK - 1)])
#define PIKE_SET_MARK(loop) \
	do { \
		pike_set_mark(p, (loop)); \
		m0 = p->marks[0] & mask; \
		ver = p->curVer; \
	} while (0)

	PIKE_PUSH(pc0);
	while (sp > 0)
	{
		RPRPikePc	pc = stack[--sp];

		for (;;)
		{
			uint32		w;
			RPRPikePc	at;
			RPRPikePc	o;
			int32		n;
			RPRPikePc	x;
			RPRPikePc	y;
			int16		loop;
			uint32		flags;
			Size		vi;

			if (unlikely((++iter & 1023) == 0))
				CHECK_FOR_INTERRUPTS();

			vi = ((Size) pc << shift) | (Size) m0;
			if (visited[vi] == ver)
				break;
			visited[vi] = ver;

			w = PIKE_FETCH(pc);
			at = pc;

			switch (PIKE_CODE(w))
			{
				case RPR_PIKE_W_VAR:
					if (p->firstPathOnly)
					{
						p->cacheBlk = curBlk;
						p->cacheBase = (uint32 *) blkWords;
						p->iterCount = iter;
						return;
					}
					pike_park(winstate, p, pc, w);
					break;

				case RPR_PIKE_W_MATCH:
					pike_record_match(ctx, currentPos);
					p->cacheBlk = curBlk;
					p->cacheBase = (uint32 *) blkWords;
					p->iterCount = iter;
					return;

				case RPR_PIKE_W_SPLIT:
					x = at + 1 + pike_sext((w >> 4) & 0x3FFF, 14);
					y = at + 1 + pike_sext(w >> 18, 14);
					goto split_f;
				case RPR_PIKE_W_SPLIT_X:
					x = (o = at + 1 + pike_sext((w >> 4) & 0x3FFF, 14), pike_indirect(o, PIKE_FETCH(o)));
					y = at + 2 + pike_sext(w >> 18, 14);
					goto split_f;
				case RPR_PIKE_W_SPLIT_Y:
					x = at + 2 + pike_sext((w >> 4) & 0x3FFF, 14);
					y = (o = at + 1 + pike_sext(w >> 18, 14), pike_indirect(o, PIKE_FETCH(o)));
					goto split_f;
				case RPR_PIKE_W_SPLIT_XY:
					x = (o = at + 1 + pike_sext((w >> 4) & 0x3FFF, 14), pike_indirect(o, PIKE_FETCH(o)));
					y = (o = at + 1 + pike_sext(w >> 18, 14), pike_indirect(o, PIKE_FETCH(o)));
			split_f:
					PIKE_PUSH(y);
					pc = x;
					continue;

				case RPR_PIKE_W_JMP:
					pc = at + 1 + pike_sext(w >> 4, 28);
					continue;

				case RPR_PIKE_W_JMP_X:
					pc = (o = at + 1 + pike_sext(w >> 4, 28), pike_indirect(o, PIKE_FETCH(o)));
					continue;

				case RPR_PIKE_W_MARK:
					loop = (int16) (w >> 4);
					if (!pike_is_marked(p, loop))
						PIKE_SET_MARK(loop);
					pc = at + 1;
					continue;

				case RPR_PIKE_W_END:
					n = 0;
					goto end_f;
				case RPR_PIKE_W_END_X:
				case RPR_PIKE_W_END_Y:
					n = 1;
					goto end_f;
				case RPR_PIKE_W_END_XY:
					n = 2;
			end_f:
					flags = (w >> 4) & 0x1F;
					if (unlikely(((w >> 9) & 0x7) == RPR_PIKE_W_LOOP_X))
					{
						loop = (int16) PIKE_FETCH(at + 1);
						n++;
					}
					else
						loop = (int16) ((w >> 9) & 0x7);
					x = (PIKE_CODE(w) & 1) ? (o = at + 1 + pike_sext((w >> 12) & 0x3FF, 10), pike_indirect(o, PIKE_FETCH(o))) :
						at + 1 + n + pike_sext((w >> 12) & 0x3FF, 10);
					y = (PIKE_CODE(w) & 2) ? (o = at + 1 + pike_sext(w >> 22, 10), pike_indirect(o, PIKE_FETCH(o))) :
						at + 1 + n + pike_sext(w >> 22, 10);
					if (pike_is_marked(p, loop))
					{
						/* see pike_closure */
						if (flags & (RPR_PIKE_END_CANEXIT |
									 RPR_PIKE_END_EMPTYLAST))
						{
							pc = y;
							continue;
						}
					}
					else
						PIKE_SET_MARK(loop);

					if (!(flags & RPR_PIKE_END_CANEXIT))
					{
						if (flags & RPR_PIKE_END_EMPTYPREF)
						{
							PIKE_PUSH(x);
							pc = y;
						}
						else
						{
							PIKE_PUSH(y);
							pc = x;
						}
					}
					else if (!(flags & RPR_PIKE_END_CANLOOP))
						pc = y;
					else if (flags & RPR_PIKE_END_RELUCTANT)
					{
						PIKE_PUSH(x);
						pc = y;
					}
					else
					{
						PIKE_PUSH(y);
						pc = x;
					}
					continue;

				default:
					elog(ERROR, "pike program has no instruction at %d", pc);
			}
			break;				/* parked on a VAR */
		}
	}
	p->cacheBlk = curBlk;
	p->cacheBase = (uint32 *) blkWords;
	p->iterCount = iter;
#undef PIKE_PUSH
#undef PIKE_FETCH
#undef PIKE_SET_MARK
}

/* pike_closure over maps or bitmaps; out of line to keep the fast path apart */
static pg_noinline void
pike_closure_slow(WindowAggState *winstate, RPRPikeProgram *p,
				  RPRNFAContext *ctx, RPRPikePc pc0, int64 currentPos)
{
	int			sp = 0;

	pike_push(p, &sp, pc0);

	while (sp > 0)
	{
		RPRPikePc	pc = p->stack[--sp];
		bool		stop = false;

		while (!stop)
		{
			uint32		w;
			RPRPikePc	at = pc;
			RPRPikePc	o;
			int32		n;
			RPRPikePc	x;
			RPRPikePc	y;
			int16		loop;
			uint32		flags;

			if ((++p->iterCount & 1023) == 0)
				CHECK_FOR_INTERRUPTS();

			Assert(pc >= 0 && pc < p->numInsts);

			{
				Size		vi = p->markKeyed ?
					(((Size) pc << p->numLoops) | (Size) p->marks[0]) : (Size) pc;

				if (p->useBits)
				{
					if (pike_bits_test(&p->visitBits, vi))
						break;
					pike_bits_set(&p->visitBits, vi);
				}
				else if (p->useMap)
				{
					uint32	   *v = pikemap_slot_inline(&p->visitMap, (uint64) vi, true);

					if (*v == p->curVer)
						break;
					*v = p->curVer;
				}
				else
				{
					if (p->visitedVer[vi] == p->curVer)
						break;
					p->visitedVer[vi] = p->curVer;
				}
			}
			w = pike_word(p, at);

			switch (PIKE_CODE(w))
			{
				case RPR_PIKE_W_VAR:
					if (p->firstPathOnly)
						return;
					if (p->useMap)
						pike_park_map(winstate, p, pc, w);
					else
						pike_park(winstate, p, pc, w);
					stop = true;
					break;

				case RPR_PIKE_W_MATCH:
					pike_record_match(ctx, currentPos);
					return;

				case RPR_PIKE_W_SPLIT:
					x = at + 1 + pike_sext((w >> 4) & 0x3FFF, 14);
					y = at + 1 + pike_sext(w >> 18, 14);
					goto split_s;
				case RPR_PIKE_W_SPLIT_X:
					x = (o = at + 1 + pike_sext((w >> 4) & 0x3FFF, 14), pike_indirect(o, pike_word(p, o)));
					y = at + 2 + pike_sext(w >> 18, 14);
					goto split_s;
				case RPR_PIKE_W_SPLIT_Y:
					x = at + 2 + pike_sext((w >> 4) & 0x3FFF, 14);
					y = (o = at + 1 + pike_sext(w >> 18, 14), pike_indirect(o, pike_word(p, o)));
					goto split_s;
				case RPR_PIKE_W_SPLIT_XY:
					x = (o = at + 1 + pike_sext((w >> 4) & 0x3FFF, 14), pike_indirect(o, pike_word(p, o)));
					y = (o = at + 1 + pike_sext(w >> 18, 14), pike_indirect(o, pike_word(p, o)));
			split_s:
					pike_push(p, &sp, y);
					pc = x;
					break;

				case RPR_PIKE_W_JMP:
					pc = at + 1 + pike_sext(w >> 4, 28);
					break;

				case RPR_PIKE_W_JMP_X:
					pc = (o = at + 1 + pike_sext(w >> 4, 28), pike_indirect(o, pike_word(p, o)));
					break;

				case RPR_PIKE_W_MARK:
					loop = (int16) (w >> 4);
					if (!pike_is_marked(p, loop))
						pike_set_mark(p, loop);
					pc = at + 1;
					break;

				case RPR_PIKE_W_END:
					n = 0;
					goto end_s;
				case RPR_PIKE_W_END_X:
				case RPR_PIKE_W_END_Y:
					n = 1;
					goto end_s;
				case RPR_PIKE_W_END_XY:
					n = 2;
			end_s:
					flags = (w >> 4) & 0x1F;
					if (unlikely(((w >> 9) & 0x7) == RPR_PIKE_W_LOOP_X))
					{
						loop = (int16) pike_word(p, at + 1);
						n++;
					}
					else
						loop = (int16) ((w >> 9) & 0x7);
					x = (PIKE_CODE(w) & 1) ? (o = at + 1 + pike_sext((w >> 12) & 0x3FF, 10), pike_indirect(o, pike_word(p, o))) :
						at + 1 + n + pike_sext((w >> 12) & 0x3FF, 10);
					y = (PIKE_CODE(w) & 2) ? (o = at + 1 + pike_sext(w >> 22, 10), pike_indirect(o, pike_word(p, o))) :
						at + 1 + n + pike_sext(w >> 22, 10);
					if (pike_is_marked(p, loop))
					{
						/*
						 * Empty iteration at or above min stops the loop.
						 * Below min, an EMPTY_LAST body leaves too, the rest
						 * taken as empty.
						 */
						if (flags & (RPR_PIKE_END_CANEXIT |
									 RPR_PIKE_END_EMPTYLAST))
						{
							pc = y;
							break;
						}
						/* below min: fall through to the must-loop path */
					}
					else
						pike_set_mark(p, loop);

					if (!(flags & RPR_PIKE_END_CANEXIT))
					{
						/* below min: loop, plus fast-forward exit */
						if (flags & RPR_PIKE_END_EMPTYPREF)
						{
							pike_push(p, &sp, x);
							pc = y;
						}
						else
						{
							pike_push(p, &sp, y);
							pc = x;
						}
					}
					else if (!(flags & RPR_PIKE_END_CANLOOP))
						pc = y;
					else if (flags & RPR_PIKE_END_RELUCTANT)
					{
						pike_push(p, &sp, x);
						pc = y;
					}
					else
					{
						pike_push(p, &sp, y);
						pc = x;
					}
					break;

				default:
					elog(ERROR, "pike program has no instruction at %d", pc);
					break;
			}
		}
	}
}

static void
pike_closure(WindowAggState *winstate, RPRPikeProgram *p, RPRNFAContext *ctx,
			 RPRPikePc pc0, int64 currentPos)
{
	if (!p->useBits && !p->useMap)
		pike_closure_fast(winstate, p, ctx, pc0, currentPos);
	else
		pike_closure_slow(winstate, p, ctx, pc0, currentPos);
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
	if (p->useBits)
		pike_bits_clear(&p->parkBits);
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
			pike_closure(winstate, p, ctx, src[i] + 1, currentPos);

			/* lower-priority sources are dropped once a match is recorded */
			if (ctx->matchUpdated)
				break;
		}
	}

	winstate->nfaStatesActive -= nsrc;

	if (p->ndense > ctx->pikeCapThreads)
	{
		int32		cap = Max(ctx->pikeCapThreads, 16);

		while (cap < p->ndense)
			cap *= 2;
		ctx->pikeThreads = repalloc_huge(ctx->pikeThreads,
										 sizeof(RPRPikePc) * cap);
		ctx->pikeCapThreads = cap;
	}
	memcpy(ctx->pikeThreads, p->dense, sizeof(RPRPikePc) * p->ndense);
	ctx->pikeNThreads = p->ndense;
	ctx->states = (p->ndense > 0) ? &RPRPikeLiveMarker : NULL;
	if (p->ndense == 0)
		winstate->nfaMaybeDead = true;
}

/*
 * pike_lazy_step
 *		Lazy advance: ctx's threads are the VARs that consumed the previous
 *		row.  Run their closure now and keep only the VARs true at
 *		currentPos, which thereby consume it; MATCH ends at currentPos - 1.
 *		allFalse runs it with no current row (partition or frame end).
 */
static void
pike_lazy_step(WindowAggState *winstate, RPRNFAContext *ctx, int64 currentPos,
			   bool allFalse)
{
	RPRPikeProgram *p = winstate->pikeProg;

	p->lazyEval = true;
	p->lazyAllFalse = allFalse;
	p->lazyVars = winstate->nfaVarMatched;
	if (ctx->pikeFresh)
	{
		ctx->pikeFresh = false;
		pike_advance_from(winstate, ctx, NULL, 0, p->startPc, currentPos - 1);
	}
	else
		pike_advance_from(winstate, ctx, ctx->pikeThreads, ctx->pikeNThreads,
						  -1, currentPos - 1);
	p->lazyEval = false;
	p->lazyAllFalse = false;
}

static void pike_kill_threads(WindowAggState *winstate, RPRNFAContext *ctx);

/*
 * pike_fast_finish
 *		Finish ctx on endPos, the row its lazy step has just consumed, when
 *		the first path from its first thread reaches MATCH before any VAR.
 *		Every other thread ranks lower, so it is dropped, and the next row is
 *		not read for the match.
 */
static void
pike_fast_finish(WindowAggState *winstate, RPRNFAContext *ctx, int64 endPos)
{
	RPRPikeProgram *p = winstate->pikeProg;
	bool		hadMatch = ctx->matchUpdated;
	RPRPikePc	pc;
	int8		ff;

	Assert(ctx->pikeNThreads > 0);

	/* The walk starts with no marks and a fresh memo, so pc decides it */
	pc = ctx->pikeThreads[0] + 1;
	if (p->useMap)
	{
		uint32	   *s = pikemap_slot(&p->ffMap, (uint64) pc, false);

		ff = s ? (int8) *s : 0;
	}
	else
		ff = p->ffResult[pc];
	if (ff == 2)
		return;

	ctx->matchUpdated = false;
	if (ff == 1)
		pike_record_match(ctx, endPos);
	else
	{
		pike_clear_marks(p);
		pike_bump_version(p);
		p->firstPathOnly = true;
		pike_closure(winstate, p, ctx, pc, endPos);
		p->firstPathOnly = false;
		if (p->useMap)
			*pikemap_slot(&p->ffMap, (uint64) pc, true) =
				ctx->matchUpdated ? 1 : 2;
		else
			p->ffResult[pc] = ctx->matchUpdated ? 1 : 2;
	}

	if (ctx->matchUpdated)
		pike_kill_threads(winstate, ctx);
	else
		ctx->matchUpdated = hadMatch;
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

		uint32		w = pike_word(p, pc);

		Assert(PIKE_CODE(w) == RPR_PIKE_W_VAR);

		if (ExecRPREvalVar(winstate, PIKE_VAR_ID(w), varMatched))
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
	ctx->pikeFresh = false;
	ctx->states = NULL;
	winstate->nfaMaybeDead = true;
}

/* Start a new merge round: no pc held yet */
static void
pike_merge_begin(RPRPikeProgram *p)
{
	pike_merge_newstamp(p);
}

/* Record ctx's threads as held for the newer contexts of this round */
static void
pike_merge_register(RPRPikeProgram *p, RPRNFAContext *ctx)
{
	for (int32 i = 0; i < ctx->pikeNThreads; i++)
	{
		RPRPikePc	pc = ctx->pikeThreads[i];

		pike_merge_hold(p, pc);
		pike_dom_hold(p, pc);
	}
}

/*
 * pike_merge_contexts
 *		Drop a newer context's thread when an older context holds the same
 *		pc, or a later copy of the same unbounded loop (dominance); free a
 *		context left with nothing.
 */
static void
pike_merge_contexts(WindowAggState *winstate)
{
	RPRPikeProgram *p = winstate->pikeProg;
	RPRNFAContext *ctx;
	RPRNFAContext *next;

	pike_merge_newstamp(p);

	for (ctx = winstate->nfaContext; ctx != NULL; ctx = next)
	{
		int32		n = 0;

		next = ctx->next;

		if (ctx->pikeNThreads == 0)
			continue;

		for (int32 i = 0; i < ctx->pikeNThreads; i++)
		{
			RPRPikePc	pc = ctx->pikeThreads[i];

			if (pike_dominated(p, pc))
			{
				winstate->nfaStatesCrossMerged++;
				winstate->nfaStatesActive--;
			}
			else
				ctx->pikeThreads[n++] = pc;
		}
		ctx->pikeNThreads = n;

		if (n == 0)
		{
			ctx->states = NULL;
			winstate->nfaMaybeDead = true;
			if (ctx->matchedState == NULL)
			{
				Assert(ctx != winstate->nfaContext);
				ExecRPRFreeContext(winstate, ctx);
				winstate->nfaContextsMerged++;
			}
			continue;
		}

		for (int32 i = 0; i < n; i++)
		{
			RPRPikePc	pc = ctx->pikeThreads[i];

			pike_merge_hold(p, pc);
			pike_dom_hold(p, pc);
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
	{
		ctx->pikeCapThreads = 16;
		ctx->pikeThreads = MemoryContextAlloc(winstate->partcontext,
											  sizeof(RPRPikePc) *
											  ctx->pikeCapThreads);
	}
	ctx->pikeNThreads = 0;
	ctx->pikeFresh = false;
	ctx->matchStartRow = startPos;

	ExecRPRLinkContextTail(winstate, ctx);

	if (debug_rpr_pike_lazy)
	{
		/* the start closure runs at startPos, against that row */
		ctx->pikeFresh = true;
		ctx->matchUpdated = false;
		ctx->states = &RPRPikeLiveMarker;
		return ctx;
	}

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

	if (debug_rpr_pike_lazy)
	{
		RPRPikeProgram *p = winstate->pikeProg;
		bool		parkMerge = p->mergeEnabled && debug_rpr_pike_park_merge;
		RPRNFAContext *next;

		if (parkMerge)
			pike_merge_begin(p);

		for (RPRNFAContext *ctx = winstate->nfaContext; ctx != NULL; ctx = next)
		{
			bool		atFrameEnd = false;

			next = ctx->next;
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
				atFrameEnd = (currentPos == ctxFrameEnd);
			}

			if (!atFrameEnd)
			{
				Assert(ctx != winstate->nfaContext ||
					   ctx->matchStartRow == winstate->nav_match_start);
				ExecRPRInvalidateDependentVars(winstate, ctx, currentPos);
			}

			p->parkMerge = parkMerge;
			p->parkMerged = 0;
			pike_lazy_step(winstate, ctx, currentPos, atFrameEnd);
			p->parkMerge = false;

			if (atFrameEnd)
				pike_kill_threads(winstate, ctx);
			else
			{
				ctx->lastProcessedRow = currentPos;
				if (debug_rpr_pike_fastfin && ctx->pikeNThreads > 0)
					pike_fast_finish(winstate, ctx, currentPos);
			}

			if (ctx->matchUpdated && winstate->rpSkipTo == ST_PAST_LAST_ROW)
				ExecRPRPruneSkippedContexts(winstate, ctx);
			next = ctx->next;	/* pruning may have freed the old next */

			if (parkMerge)
			{
				if (ctx->pikeNThreads > 0)
					pike_merge_register(p, ctx);
				else if (p->parkMerged > 0 && ctx->matchedState == NULL &&
						 ctx != winstate->nfaContext)
				{
					/* left with nothing after losing threads to older ones */
					ctx->states = NULL;
					ExecRPRFreeContext(winstate, ctx);
					winstate->nfaContextsMerged++;
				}
			}
		}

		if (p->mergeEnabled && !parkMerge)
			pike_merge_contexts(winstate);
		return;
	}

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
			if (debug_rpr_pike_lazy)
			{
				/* closures still pending may reach MATCH at lastPos */
				pike_lazy_step(winstate, ctx, lastPos + 1, true);
				if (ctx->matchUpdated && winstate->rpSkipTo == ST_PAST_LAST_ROW)
					ExecRPRPruneSkippedContexts(winstate, ctx);
			}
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
