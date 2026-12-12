/*-------------------------------------------------------------------------
 *
 * execRPR.h
 *	  prototypes for execRPR.c (NFA-based Row Pattern Recognition engine)
 *
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * src/include/executor/execRPR.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef EXECRPR_H
#define EXECRPR_H

#include "nodes/execnodes.h"

/* Matching engine, selected by debug_rpr_engine */
typedef enum RPREngine
{
	RPR_ENGINE_NFA,				/* flat-array NFA with counters (execRPR.c) */
	RPR_ENGINE_PIKE,			/* Pike VM prototype (execRPRPike.c) */
} RPREngine;

extern PGDLLIMPORT int debug_rpr_engine;
extern PGDLLIMPORT bool debug_rpr_absorb;
extern PGDLLIMPORT bool debug_rpr_dominate;
extern PGDLLIMPORT bool debug_rpr_pike_lazy;
extern PGDLLIMPORT bool debug_rpr_pike_fastfin;
extern PGDLLIMPORT bool debug_rpr_pike_bitmap;
extern PGDLLIMPORT bool debug_rpr_pike_park_merge;

/* Liveness marker the pike engine stores in states/matchedState */
extern PGDLLIMPORT RPRNFAState RPRPikeLiveMarker;

/* NFA context management */
extern RPRNFAContext *ExecRPRStartContext(WindowAggState *winstate,
										  int64 startPos);
extern void ExecRPRFreeContext(WindowAggState *winstate, RPRNFAContext *ctx);

/* NFA processing */
extern void ExecRPRProcessRow(WindowAggState *winstate, int64 currentPos);
extern void ExecRPRCleanupDeadContexts(WindowAggState *winstate,
									   RPRNFAContext *excludeCtx);
extern void ExecRPRFinalizeAllContexts(WindowAggState *winstate, int64 lastPos);

/* NFA statistics */
extern void ExecRPRRecordContextSuccess(WindowAggState *winstate,
										int64 matchLen);
extern void ExecRPRRecordContextFailure(WindowAggState *winstate,
										int64 failedLen);

/* Helpers shared between execRPR.c and execRPRPike.c */
extern RPRNFAContext *ExecRPRMakeContext(WindowAggState *winstate);
extern void ExecRPRLinkContextTail(WindowAggState *winstate,
								   RPRNFAContext *ctx);
extern void ExecRPRPruneSkippedContexts(WindowAggState *winstate,
										RPRNFAContext *ctx);
extern void ExecRPRInvalidateDependentVars(WindowAggState *winstate,
										   RPRNFAContext *ctx,
										   int64 currentPos);
extern bool ExecRPREvalVar(WindowAggState *winstate, RPRVarId varId,
						   RPRVarMatch *varMatched);

/* Pike VM engine (execRPRPike.c) */
extern void ExecRPRPikeInit(WindowAggState *winstate);
extern RPRNFAContext *ExecRPRPikeStartContext(WindowAggState *winstate,
											  int64 startPos);
extern void ExecRPRPikeProcessRow(WindowAggState *winstate, int64 currentPos);
extern void ExecRPRPikeFinalizeAllContexts(WindowAggState *winstate,
										   int64 lastPos);
extern void ExecRPRPikeReleaseThreads(WindowAggState *winstate,
									  RPRNFAContext *ctx);

#endif							/* EXECRPR_H */
