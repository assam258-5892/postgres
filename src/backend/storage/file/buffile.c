/*-------------------------------------------------------------------------
 *
 * buffile.c
 *	  Management of large buffered temporary files.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/backend/storage/file/buffile.c
 *
 * NOTES:
 *
 * BufFiles provide a very incomplete emulation of stdio atop virtual Files
 * (as managed by fd.c).  현재는 stdio의 버퍼링된 I/O 측면만 지원한다: 저수준
 * File의 읽기나 쓰기는 버퍼가 채워지거나 내려쓰일 때만 일어난다.  가상 File에
 * 접근하는 빈도를 줄이면 파일 디스크립터 열기/닫기의 "thrashing"이 줄어들므로,
 * 이는 일반 커널 파일보다 가상 File에서 훨씬 더 큰 이득이다.  다만 온전한
 * 블록은 버퍼를 거치지 않고 파일과 호출자의 메모리 사이를 곧바로 오가며, 버퍼에
 * 있는 블록만은 거기서 읽는다.
 *
 * 읽기와 쓰기는 버퍼 풀을 공유하며, 버퍼 하나는 블록 하나를 담는다.  쓴
 * 데이터는 버퍼가 재사용되거나 파일이 디스크에서 완전해야 할 때까지 버퍼에
 * 머문다.  풀은 점유된(held) 블록(BufFileHoldBlock() 참조)마다 버퍼 하나,
 * 움직이는 위치에 하나, 그리고 temp_file_extra_buffers개를 더 가질 수 있다.
 * 풀이 차면 블록이 점유되지 않은 버퍼 중 가장 오래전에 사용된 것을 재사용한다.
 * 버퍼는 work_mem에 계산되지 않는다.
 *
 * tuplestore처럼 한 파일에 위치를 여럿 두는 호출자는 한 번에 하나만 움직이고,
 * 쉬고 있는 위치들의 블록은 점유해 둔다.  한 위치가 움직이기 시작해서 다른
 * 위치가 움직일 때까지의 접근들이 하나의 걷기(walk)이다(BufFileStartWalk()
 * 참조).
 *
 * 긴 걷기는 점유되지 않은 버퍼를 모두 돌아가며 써서, 다시 필요한 블록까지
 * 밀어낸다.  BufFileUseSteppingStones() 이후에는 걷기가 징검다리(stepping
 * stones)처럼 자기 버퍼 둘만 번갈아 쓰고 나머지는 건드리지 않는다.  정확한
 * 순서는 BufFileTakeBuffer()를 참조한다.
 *
 * temp_blks_read는 읽기로든, 쓰기 전에 빈틈을 채우기 위해서든 파일에서 가져온
 * 블록마다 하나씩 세고, temp_blks_written은 내려쓴 버퍼나 직접 쓴 블록마다
 * 하나씩 센다.
 *
 * Note that BufFile structs are allocated with palloc(), and therefore
 * will go away automatically at query/transaction end.  Since the underlying
 * virtual Files are made with OpenTemporaryFile, all resources for
 * the file are certain to be cleaned up even if processing is aborted
 * by ereport(ERROR).  The data structures required are made in the
 * palloc context that was current when the BufFile was created, and
 * any external resources such as temp files are owned by the ResourceOwner
 * that was current at that time.
 *
 * BufFile also supports temporary files that exceed the OS file size limit
 * (by opening multiple fd.c temporary files).  This is an essential feature
 * for sorts and hashjoins on large amounts of data.
 *
 * BufFile supports temporary files that can be shared with other backends, as
 * infrastructure for parallel execution.  Such files need to be created as a
 * member of a SharedFileSet that all participants are attached to.
 *
 * BufFile also supports temporary files that can be used by the single backend
 * when the corresponding files need to be survived across the transaction and
 * need to be opened and closed multiple times.  Such files need to be created
 * as a member of a FileSet.
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include "commands/tablespace.h"
#include "common/int.h"
#include "executor/instrument.h"
#include "miscadmin.h"
#include "pgstat.h"
#include "port/pg_bitutils.h"
#include "storage/buffile.h"
#include "storage/bufmgr.h"
#include "storage/fd.h"
#include "utils/memutils.h"
#include "utils/resowner.h"
#include "utils/wait_event.h"

/*
 * We break BufFiles into gigabyte-sized segments, regardless of RELSEG_SIZE.
 * The reason is that we'd like large BufFiles to be spread across multiple
 * tablespaces when available.
 */
#define BUFFILE_SEG_SHIFT		30
#define MAX_PHYSICAL_FILESIZE	((pgoff_t) 1 << BUFFILE_SEG_SHIFT)
#define BUFFILE_SEG_SIZE		(MAX_PHYSICAL_FILESIZE / BLCKSZ)

/* 버퍼는 한 블록 길이이므로 세그먼트에 걸치는 일이 없다 */
StaticAssertDecl(MAX_PHYSICAL_FILESIZE % BLCKSZ == 0,
				 "BufFile segment size must be a multiple of BLCKSZ");

/*
 * 위치는 세그먼트들을 차례로 이어 놓은 논리 파일 안의 바이트 오프셋으로
 * 유지한다.  위치는 결코 음수가 아니며, 세그먼트 번호도 마찬가지다.
 */
#define BufFileLogicalPos(fileno, offset) \
	(((int64) (fileno) << BUFFILE_SEG_SHIFT) + (offset))
#define BufFilePosFile(lpos)	((int) ((lpos) >> BUFFILE_SEG_SHIFT))
#define BufFilePosOffset(lpos)	((pgoff_t) ((lpos) & (MAX_PHYSICAL_FILESIZE - 1)))
#define BufFileBlockStart(blkno)	((int64) (blkno) * BLCKSZ)

/* 세그먼트 번호가 int에 들어가도록 정한 가장 먼 위치 */
#define BUFFILE_MAX_POS		BufFileLogicalPos(INT_MAX, 0)

/* 걷기가 가질 수 있는 스톤의 최대 수(걷기가 있는 블록 포함); NOTES 참조 */
#define BUFFILE_STONES	2

/* GUC: BufFile이 자기 버퍼와 점유된 블록의 버퍼 외에 가질 수 있는 버퍼 수 */
int			temp_file_extra_buffers = 1;

/*
 * 풀의 버퍼 하나.  블록 blkno의 바이트 [validlo, validhi)를 가지며, 이는 논리
 * 크기를 넘어서지 않는다.  유효한 바이트 안의 [dirtylo, dirtyhi) 바이트는
 * 디스크의 파일보다 새롭다.  각각 범위가 하나뿐이므로, 유효한 바이트와 떨어진
 * 곳에 쓰면 그 사이의 빈틈을 채운다(BufFileFillGap() 참조).  두 버퍼가 같은
 * 블록을 가지는 일은 없다.
 */
typedef struct BufFileBuffer
{
	int64		blkno;			/* 버퍼의 블록, 없으면 -1 */
	int			validlo;		/* 유효한 바이트의 시작 */
	int			validhi;		/* 그 끝; 없으면 validlo와 같다 */
	int			dirtylo;		/* 내려쓸 바이트의 시작 */
	int			dirtyhi;		/* 그 끝; 깨끗하면 dirtylo와 같다 */
	int			holds;			/* 블록에 대한 점유 수 */
	int			bucketnext;		/* 해시 체인의 다음 버퍼, 또는 -1 */
	int			lruprev;		/* 더 최근에 사용된 이웃, 또는 -1 */
	int			lrunext;		/* 더 오래전에 사용된 이웃, 또는 -1 */
	char	   *data;			/* BLCKSZ 바이트 */
} BufFileBuffer;

/*
 * This data structure represents a buffered file that consists of one or
 * more physical files (each accessed through a virtual file descriptor
 * managed by fd.c).
 */
struct BufFile
{
	int			numFiles;		/* number of physical files in set */

	/*
	 * BufFileAppend()가 대상의 마지막 파일을 짧게 남긴 경우가 아니면, 마지막을
	 * 제외한 모든 파일은 아직 버퍼에 있는 것까지 세어 길이가 정확히
	 * MAX_PHYSICAL_FILESIZE이다.
	 */
	File	   *files;			/* palloc'd array with numFiles entries */

	bool		isInterXact;	/* keep open over transactions? */
	bool		readOnly;		/* has the file been set to read only? */

	FileSet    *fileset;		/* space for fileset based segment files */
	const char *name;			/* name of fileset based BufFile */

	/*
	 * resowner는 기반 임시 파일에 사용할 ResourceOwner이고, context는 처음
	 * 필요할 때 버퍼를 할당하는 곳이다.
	 */
	ResourceOwner resowner;
	MemoryContext context;

	int64		pos;			/* 논리 파일에서 다음 읽기/쓰기 위치 */

	/*
	 * 아직 쓰지 않은 버퍼를 포함한 논리 크기.  그 아래에서 디스크의 파일에 없는
	 * 바이트는 구멍(hole)이며, 0으로 읽힌다.  읽기 전용으로 연 파일은 무언가가
	 * 필요로 할 때까지 -1이며, 그 파일의 읽기는 디스크의 파일이 끝나는 곳에서
	 * 멈춘다.
	 */
	int64		size;

	/*
	 * 버퍼 풀.  버퍼는 그 수가 nheld + maxunheld보다 적은 동안, 처음 필요할 때
	 * 할당된다.
	 */
	BufFileBuffer *bufs;		/* nbufs개 항목 */
	int			nbufs;			/* 할당된 버퍼 수 */
	int			nheld;			/* 블록이 점유된 버퍼 수 */
	int			maxunheld;		/* 그 외에 허용되는 버퍼 수 */
	int			lastbuf;		/* 마지막으로 사용한 버퍼의 인덱스, 또는 -1;
								 * 블록 walkblk를 가진다 */

	/*
	 * LRU 리스트는 캐시로, 점유되지도 않고 스톤도 아닌 버퍼들이며 블록이 없는
	 * 것이 맨 뒤에 있다.  lastbuf가 리스트에 있으면 맨 앞이므로, 거기에 다시
	 * 접근할 때는 고칠 순서가 없다.
	 */
	int			lruhead;		/* 가장 최근에 사용된 것, 또는 -1 */
	int			lrutail;		/* 가장 오래전에 사용된 것, 또는 -1 */

	int		   *buckets;		/* 해시 체인의 헤드들, 또는 NULL */
	int64		bucketmask;		/* 버킷 수 - 1 */

	/*
	 * 블록들을 지나는 접근의 걷기; 위의 NOTES 참조.  스톤은 use_stones일 때만
	 * 둔다.  스톤마다 버퍼가 있고 점유되지 않는다.
	 */
	bool		use_stones;		/* BufFileUseSteppingStones() 참조 */
	int64		walkblk;		/* 마지막으로 접근한 블록, 또는 -1 */
	int			nstones;		/* 스톤 수 */
	int64		stones[BUFFILE_STONES]; /* 그 블록들, 오래된 것부터; walkblk가
										 * 스톤이면 마지막이다 */
};

static BufFile *makeBufFileCommon(int nfiles);
static void BufFileAddStone(BufFile *file, int64 blkno);
static void BufFilePassBlocks(BufFile *file, int64 first, int64 last);
static bool BufFileRemoveStone(BufFile *file, int64 blkno);
static void BufFileDropStone(BufFile *file, int64 blkno);
static BufFile *makeBufFile(File firstfile);
static void extendBufFile(BufFile *file);
static void BufFileWriteAt(BufFile *file, int64 start, const void *src,
						   size_t nbytes);
static void BufFileSetBlock(BufFile *file, int i, int64 blkno);
static inline int BufFileFindBuffer(BufFile *file, int64 blkno);
static void BufFileFlushBuffer(BufFile *file, BufFileBuffer *buf);
static void BufFileFlush(BufFile *file);
static File MakeNewFileSetSegment(BufFile *buffile, int segment);
static int64 BufFileDiskSize(BufFile *file);
static void BufFileFillSegments(BufFile *file, int64 end);

/*
 * Create BufFile and perform the common initialization.
 */
static BufFile *
makeBufFileCommon(int nfiles)
{
	BufFile    *file = palloc_object(BufFile);

	file->numFiles = nfiles;
	file->isInterXact = false;
	file->resowner = CurrentResourceOwner;
	file->context = CurrentMemoryContext;
	file->pos = 0;
	file->size = 0;
	file->bufs = NULL;
	file->nbufs = 0;
	file->nheld = 0;
	file->maxunheld = 1 + temp_file_extra_buffers;
	file->lastbuf = -1;
	file->lruhead = -1;
	file->lrutail = -1;
	file->buckets = NULL;
	file->bucketmask = 0;
	file->use_stones = false;
	file->walkblk = -1;
	file->nstones = 0;

	return file;
}

/*
 * Create a BufFile given the first underlying physical file.
 * NOTE: caller must set isInterXact if appropriate.
 */
static BufFile *
makeBufFile(File firstfile)
{
	BufFile    *file = makeBufFileCommon(1);

	file->files = palloc_object(File);
	file->files[0] = firstfile;
	file->readOnly = false;
	file->fileset = NULL;
	file->name = NULL;

	return file;
}

/*
 * Add another component temp file.
 */
static void
extendBufFile(BufFile *file)
{
	File		pfile;
	ResourceOwner oldowner;

	/* Be sure to associate the file with the BufFile's resource owner */
	oldowner = CurrentResourceOwner;
	CurrentResourceOwner = file->resowner;

	if (file->fileset == NULL)
		pfile = OpenTemporaryFile(file->isInterXact);
	else
		pfile = MakeNewFileSetSegment(file, file->numFiles);

	Assert(pfile >= 0);

	CurrentResourceOwner = oldowner;

	file->files = repalloc_array(file->files, File, file->numFiles + 1);
	file->files[file->numFiles] = pfile;
	file->numFiles++;
}

/*
 * Create a BufFile for a new temporary file (which will expand to become
 * multiple temporary files if more than MAX_PHYSICAL_FILESIZE bytes are
 * written to it).
 *
 * If interXact is true, the temp file will not be automatically deleted
 * at end of transaction.
 *
 * Note: if interXact is true, the caller had better be calling us in a
 * memory context, and with a resource owner, that will survive across
 * transaction boundaries.
 */
BufFile *
BufFileCreateTemp(bool interXact)
{
	BufFile    *file;
	File		pfile;

	/*
	 * Ensure that temp tablespaces are set up for OpenTemporaryFile to use.
	 * Possibly the caller will have done this already, but it seems useful to
	 * double-check here.  Failure to do this at all would result in the temp
	 * files always getting placed in the default tablespace, which is a
	 * pretty hard-to-detect bug.  Callers may prefer to do it earlier if they
	 * want to be sure that any required catalog access is done in some other
	 * resource context.
	 */
	PrepareTempTablespaces();

	pfile = OpenTemporaryFile(interXact);
	Assert(pfile >= 0);

	file = makeBufFile(pfile);
	file->isInterXact = interXact;

	return file;
}

/*
 * Build the name for a given segment of a given BufFile.
 */
static void
FileSetSegmentName(char *name, const char *buffile_name, int segment)
{
	snprintf(name, MAXPGPATH, "%s.%d", buffile_name, segment);
}

/*
 * Create a new segment file backing a fileset based BufFile.
 */
static File
MakeNewFileSetSegment(BufFile *buffile, int segment)
{
	char		name[MAXPGPATH];
	File		file;

	/*
	 * It is possible that there are files left over from before a crash
	 * restart with the same name.  In order for BufFileOpenFileSet() not to
	 * get confused about how many segments there are, we'll unlink the next
	 * segment number if it already exists.
	 */
	FileSetSegmentName(name, buffile->name, segment + 1);
	FileSetDelete(buffile->fileset, name, true);

	/* Create the new segment. */
	FileSetSegmentName(name, buffile->name, segment);
	file = FileSetCreate(buffile->fileset, name);

	/* FileSetCreate would've errored out */
	Assert(file > 0);

	return file;
}

/*
 * Create a BufFile that can be discovered and opened read-only by other
 * backends that are attached to the same SharedFileSet using the same name.
 *
 * The naming scheme for fileset based BufFiles is left up to the calling code.
 * The name will appear as part of one or more filenames on disk, and might
 * provide clues to administrators about which subsystem is generating
 * temporary file data.  Since each SharedFileSet object is backed by one or
 * more uniquely named temporary directory, names don't conflict with
 * unrelated SharedFileSet objects.
 */
BufFile *
BufFileCreateFileSet(FileSet *fileset, const char *name)
{
	BufFile    *file;

	file = makeBufFileCommon(1);
	file->fileset = fileset;
	file->name = pstrdup(name);
	file->files = palloc_object(File);
	file->files[0] = MakeNewFileSetSegment(file, 0);
	file->readOnly = false;

	return file;
}

/*
 * Open a file that was previously created in another backend (or this one)
 * with BufFileCreateFileSet in the same FileSet using the same name.
 * The backend that created the file must have called BufFileClose() or
 * BufFileExportFileSet() to make sure that it is ready to be opened by other
 * backends and render it read-only.  If missing_ok is true, which indicates
 * that missing files can be safely ignored, then return NULL if the BufFile
 * with the given name is not found, otherwise, throw an error.
 */
BufFile *
BufFileOpenFileSet(FileSet *fileset, const char *name, int mode,
				   bool missing_ok)
{
	BufFile    *file;
	char		segment_name[MAXPGPATH];
	Size		capacity = 16;
	File	   *files;
	int			nfiles = 0;

	files = palloc_array(File, capacity);

	/*
	 * We don't know how many segments there are, so we'll probe the
	 * filesystem to find out.
	 */
	for (;;)
	{
		/* See if we need to expand our file segment array. */
		if (nfiles + 1 > capacity)
		{
			capacity *= 2;
			files = repalloc_array(files, File, capacity);
		}
		/* Try to load a segment. */
		FileSetSegmentName(segment_name, name, nfiles);
		files[nfiles] = FileSetOpen(fileset, segment_name, mode);
		if (files[nfiles] <= 0)
			break;
		++nfiles;

		CHECK_FOR_INTERRUPTS();
	}

	/*
	 * If we didn't find any files at all, then no BufFile exists with this
	 * name.
	 */
	if (nfiles == 0)
	{
		/* free the memory */
		pfree(files);

		if (missing_ok)
			return NULL;

		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not open temporary file \"%s\" from BufFile \"%s\": %m",
						segment_name, name)));
	}

	file = makeBufFileCommon(nfiles);
	file->files = files;
	file->readOnly = (mode == O_RDONLY);
	file->fileset = fileset;
	file->name = pstrdup(name);
	file->size = file->readOnly ? -1 : BufFileDiskSize(file);

	return file;
}

/*
 * Delete a BufFile that was created by BufFileCreateFileSet in the given
 * FileSet using the given name.
 *
 * It is not necessary to delete files explicitly with this function.  It is
 * provided only as a way to delete files proactively, rather than waiting for
 * the FileSet to be cleaned up.
 *
 * Only one backend should attempt to delete a given name, and should know
 * that it exists and has been exported or closed otherwise missing_ok should
 * be passed true.
 */
void
BufFileDeleteFileSet(FileSet *fileset, const char *name, bool missing_ok)
{
	char		segment_name[MAXPGPATH];
	int			segment = 0;
	bool		found = false;

	/*
	 * We don't know how many segments the file has.  We'll keep deleting
	 * until we run out.  If we don't manage to find even an initial segment,
	 * raise an error.
	 */
	for (;;)
	{
		FileSetSegmentName(segment_name, name, segment);
		if (!FileSetDelete(fileset, segment_name, true))
			break;
		found = true;
		++segment;

		CHECK_FOR_INTERRUPTS();
	}

	if (!found && !missing_ok)
		elog(ERROR, "could not delete unknown BufFile \"%s\"", name);
}

/*
 * BufFileExportFileSet --- flush and make read-only, in preparation for sharing.
 */
void
BufFileExportFileSet(BufFile *file)
{
	/* Must be a file belonging to a FileSet. */
	Assert(file->fileset != NULL);

	/* It's probably a bug if someone calls this twice. */
	Assert(!file->readOnly);

	BufFileFlush(file);
	file->readOnly = true;
}

/*
 * Close a BufFile
 *
 * Like fclose(), this also implicitly FileCloses the underlying File.
 */
void
BufFileClose(BufFile *file)
{
	int			i;

	/*
	 * 아직 쓰지 않은 데이터를 내려쓰되, fileset의 파일만 그렇게 한다.  임시
	 * 파일은 아래에서 삭제되며, 여기서 쓰기가 실패하면 그 파일이 샌다.
	 */
	if (file->fileset != NULL)
		BufFileFlush(file);
	/* close and delete the underlying file(s) */
	for (i = 0; i < file->numFiles; i++)
		FileClose(file->files[i]);
	/* release the buffer space */
	for (i = 0; i < file->nbufs; i++)
		pfree(file->bufs[i].data);
	if (file->bufs != NULL)
		pfree(file->bufs);
	if (file->buckets != NULL)
		pfree(file->buckets);
	pfree(file->files);
	pfree(file);
}

/*
 * BufFileRehash
 *
 * 풀이 가진 버퍼 수보다 많은, 2의 거듭제곱 개의 버킷으로 해시 체인을 다시
 * 만들어 체인이 짧아지게 한다.
 */
static void
BufFileRehash(BufFile *file)
{
	int			nbuckets = (int) pg_nextpower2_32((uint32) file->nbufs + 1);
	int		   *buckets;

	buckets = MemoryContextAlloc(file->context, nbuckets * sizeof(int));
	memset(buckets, -1, nbuckets * sizeof(int));
	if (file->buckets != NULL)
		pfree(file->buckets);
	file->buckets = buckets;
	file->bucketmask = nbuckets - 1;
	for (int i = 0; i < file->nbufs; i++)
	{
		BufFileBuffer *buf = &file->bufs[i];

		buf->bucketnext = -1;
		if (buf->blkno >= 0)
		{
			int		   *head = &file->buckets[buf->blkno & file->bucketmask];

			buf->bucketnext = *head;
			*head = i;
		}
	}
}

/*
 * BufFileIsStone
 *
 * 블록 'blkno'가 걷기의 스톤인가?
 */
static inline bool
BufFileIsStone(BufFile *file, int64 blkno)
{
	for (int k = 0; k < file->nstones; k++)
	{
		if (file->stones[k] == blkno)
			return true;
	}
	return false;
}

/*
 * BufFileLruRemove
 *
 * 버퍼 'i'를 LRU 리스트에서 뺀다.
 */
static inline void
BufFileLruRemove(BufFile *file, int i)
{
	BufFileBuffer *buf = &file->bufs[i];

	if (buf->lruprev >= 0)
		file->bufs[buf->lruprev].lrunext = buf->lrunext;
	else
	{
		Assert(file->lruhead == i);
		file->lruhead = buf->lrunext;
	}
	if (buf->lrunext >= 0)
		file->bufs[buf->lrunext].lruprev = buf->lruprev;
	else
	{
		Assert(file->lrutail == i);
		file->lrutail = buf->lruprev;
	}
	buf->lruprev = buf->lrunext = -1;
}

/*
 * BufFileLruAddHead
 *
 * LRU 리스트에 없는 버퍼 'i'를 가장 최근에 사용된 것으로 넣는다.
 */
static inline void
BufFileLruAddHead(BufFile *file, int i)
{
	BufFileBuffer *buf = &file->bufs[i];

	buf->lruprev = -1;
	buf->lrunext = file->lruhead;
	if (file->lruhead >= 0)
		file->bufs[file->lruhead].lruprev = i;
	else
		file->lrutail = i;
	file->lruhead = i;
}

/*
 * BufFileLruAddTail
 *
 * LRU 리스트에 없는 버퍼 'i'를 가장 먼저 재사용될 것으로 넣는다.
 */
static inline void
BufFileLruAddTail(BufFile *file, int i)
{
	BufFileBuffer *buf = &file->bufs[i];

	buf->lruprev = file->lrutail;
	buf->lrunext = -1;
	if (file->lrutail >= 0)
		file->bufs[file->lrutail].lrunext = i;
	else
		file->lruhead = i;
	file->lrutail = i;
}

#ifdef USE_ASSERT_CHECKING
/*
 * BufFileCheckPool
 *
 * 버퍼마다 점유, 스톤, LRU 리스트 중 정확히 한 곳에 있는지, 그리고 걷기가
 * 그것과 맞는지 검사한다.
 */
static void
BufFileCheckPool(BufFile *file)
{
	int			nheld = 0;
	int			nlru = 0;
	int			prev = -1;

	for (int i = 0; i < file->nbufs; i++)
	{
		BufFileBuffer *buf = &file->bufs[i];

		Assert(buf->holds >= 0 && (buf->holds == 0 || buf->blkno >= 0));
		if (buf->holds > 0)
			nheld++;
	}
	Assert(nheld == file->nheld);
	Assert(file->lastbuf < 0 ||
		   (file->lastbuf < file->nbufs &&
			file->bufs[file->lastbuf].blkno == file->walkblk));
	Assert(file->nstones >= 0 && file->nstones <= BUFFILE_STONES);
	Assert(file->use_stones || file->nstones == 0);
	for (int k = 0; k < file->nstones; k++)
	{
		int			i = BufFileFindBuffer(file, file->stones[k]);

		Assert(i >= 0 && file->bufs[i].holds == 0);
		Assert(k == 0 || file->stones[k] != file->stones[0]);
		Assert(file->stones[k] != file->walkblk || k == file->nstones - 1);
	}

	/* LRU 리스트에는 나머지 버퍼만 빠짐없이 있고, 블록이 없는 것은 맨 뒤다 */
	for (int i = file->lruhead; i >= 0; i = file->bufs[i].lrunext)
	{
		BufFileBuffer *buf = &file->bufs[i];

		Assert(buf->lruprev == prev);
		Assert(buf->holds == 0);
		Assert(buf->blkno < 0 || !BufFileIsStone(file, buf->blkno));
		Assert(buf->blkno < 0 || prev < 0 || file->bufs[prev].blkno >= 0);
		Assert(i != file->lastbuf || prev < 0);
		prev = i;
		nlru++;
	}
	Assert(prev == file->lrutail);
	Assert(nlru == file->nbufs - file->nheld - file->nstones);
}

/*
 * BufFileCountHolds
 *
 * 호출자 자신의 단언(assertion)을 위한, 블록 'blkno'의 점유 수, 또는 -1이면
 * 모든 블록의 점유 수.
 */
int
BufFileCountHolds(BufFile *file, int64 blkno)
{
	int			holds = 0;

	for (int i = 0; i < file->nbufs; i++)
	{
		if (blkno < 0 || file->bufs[i].blkno == blkno)
			holds += file->bufs[i].holds;
	}
	return holds;
}
#else
#define BufFileCheckPool(file)	((void) 0)
#endif

/*
 * BufFileLimitBuffers
 *
 * 배치마다 파일을 하나 열고 각 파일을 차례로 지나가는 사용자처럼 버퍼가 더
 * 많아도 얻는 것이 없는 사용자를 위해, 파일이 점유된 블록의 버퍼 외에 가질 수
 * 있는 버퍼 수를 'nbufs'(최소 하나)로 낮춘다.  현재 한도 이상인 값은 무시한다.
 * 한도를 넘는 버퍼는 내려쓰고 해제하며, 점유된 버퍼에서 멈춘다.
 */
void
BufFileLimitBuffers(BufFile *file, int nbufs)
{
	nbufs = Max(nbufs, 1);
	if (nbufs >= file->maxunheld)
		return;

	/* 플러시가 실패할 수 있으므로, 버퍼를 해제한 뒤에 한도를 낮춘다 */
	while (file->nbufs > file->nheld + nbufs)
	{
		int			i = file->nbufs - 1;
		BufFileBuffer *buf = &file->bufs[i];

		if (buf->holds > 0)
			break;
		BufFileFlushBuffer(file, buf);
		BufFileSetBlock(file, i, -1);
		BufFileLruRemove(file, i);
		pfree(buf->data);
		file->nbufs--;
		if (file->lastbuf == i)
			file->lastbuf = -1;
	}
	file->maxunheld = nbufs;
	BufFileCheckPool(file);
}

/*
 * BufFileUseSteppingStones
 *
 * 인접 블록을 지나는 걷기가 버퍼 둘에 머물게 해, 점유되지 않은 나머지 버퍼가
 * 흩어진 접근의 블록을 간직하게 한다; 위의 NOTES 참조.  점프해 간 블록으로
 * 돌아오는 호출자에게 맞고, 방금 걸어 지나온 블록으로 돌아오는 호출자에게는
 * 맞지 않는다.
 */
void
BufFileUseSteppingStones(BufFile *file)
{
	file->use_stones = true;
}

/*
 * BufFileStartWalk
 *
 * 걷기를 끝내고, 파일을 방금 seek해 둔 다른 위치의 걷기를 시작한다.  그러지
 * 않으면 그 위치의 첫 접근이 이전 위치에서의 점프로 보인다.  'blkno'는 그
 * 위치가 지금까지 점유하다가 BufFileUnholdBlock()으로 내놓은 블록이고, 점유한
 * 것이 없었으면 -1이다.  내놓은 블록은 다른 위치가 아직 점유하고 있지 않으면 새
 * 걷기 자신의 것이 된다.  데이터는 읽지도 쓰지도 않는다.
 */
void
BufFileStartWalk(BufFile *file, int64 blkno)
{
	bool		own = blkno >= 0;

	/* 이전 걷기의 스톤은 캐시에 남고, 새것일수록 더 최근에 사용된 것이 된다 */
	while (file->nstones > 0)
		BufFileDropStone(file, file->stones[0]);

	file->walkblk = own ? blkno : file->pos / BLCKSZ;
	file->lastbuf = own ? BufFileFindBuffer(file, blkno) : -1;
	if (file->lastbuf >= 0 && file->bufs[file->lastbuf].holds == 0)
	{
		if (file->use_stones)
			BufFileAddStone(file, blkno);
		else if (file->lruhead != file->lastbuf)
			file->lastbuf = -1; /* 다음 접근이 맨 앞으로 옮긴다 */
	}
	BufFileCheckPool(file);
}

/*
 * BufFileRestBlock
 *
 * 여기서 쉬는 위치가 점유할 블록: 현재 위치의 블록.  다만 걷기가 막 블록의 끝에
 * 닿았고 아직 어떤 버퍼도 다음 블록을 가지지 않았다면, 점유할 수 있는 것은
 * 걷기가 있던 블록뿐이다.
 */
int64
BufFileRestBlock(BufFile *file)
{
	int64		blkno = file->pos / BLCKSZ;

	if (file->pos % BLCKSZ == 0 && file->walkblk == blkno - 1 &&
		BufFileFindBuffer(file, blkno) < 0 &&
		BufFileFindBuffer(file, file->walkblk) >= 0)
		return file->walkblk;
	return blkno;
}

/*
 * BufFileAddStone
 *
 * 이미 스톤이거나 캐시에 있는 블록 'blkno'를 가장 새 스톤으로 만든다.  이미
 * 스톤인 경우가 아니면 자리가 있다: 걷기는 많아야 하나로 시작하고, 스톤이 둘일
 * 때의 미스는 하나를 재사용한다.
 */
static void
BufFileAddStone(BufFile *file, int64 blkno)
{
	if (!BufFileRemoveStone(file, blkno))
		BufFileLruRemove(file, BufFileFindBuffer(file, blkno));
	Assert(file->nstones < BUFFILE_STONES);
	file->stones[file->nstones++] = blkno;
}

/*
 * BufFilePassBlocks
 *
 * 읽기나 쓰기가 버퍼 없이 지나간 블록 'first'부터 'last'까지를 걷는 순서대로
 * 지나도록 걷기를 옮긴다.  그러지 않으면 다음 접근이 점프로 보인다.  그중
 * 스톤이 되는 블록은 없지만, 쓰기는 스톤에서 끝날 수 있다.
 */
static void
BufFilePassBlocks(BufFile *file, int64 first, int64 last)
{
	if (first < file->walkblk - 1 || first > file->walkblk + 1)
		BufFileDropStone(file, file->walkblk);
	file->walkblk = last;
	file->lastbuf = -1;
	if (BufFileIsStone(file, last))
		BufFileAddStone(file, last);
}

/*
 * BufFileRemoveStone
 *
 * 블록 'blkno'가 스톤이면 스톤에서 빼고 true를 반환한다.  호출자에게는 그
 * 버퍼를 둘 다른 곳이 있다.
 */
static bool
BufFileRemoveStone(BufFile *file, int64 blkno)
{
	for (int k = 0; k < file->nstones; k++)
	{
		if (file->stones[k] == blkno)
		{
			memmove(&file->stones[k], &file->stones[k + 1],
					(file->nstones - k - 1) * sizeof(int64));
			file->nstones--;
			return true;
		}
	}
	return false;
}

/*
 * BufFileDropStone
 *
 * 블록 'blkno'가 스톤이면 캐시에 남긴다.  어떤 위치가 그 블록으로 돌아올 수
 * 있으므로, 캐시에서 가장 최근에 사용된 것으로 둔다.
 */
static void
BufFileDropStone(BufFile *file, int64 blkno)
{
	if (BufFileRemoveStone(file, blkno))
		BufFileLruAddHead(file, BufFileFindBuffer(file, blkno));
}

/*
 * BufFileTellBlock
 *
 * 현재 위치의 블록.
 */
int64
BufFileTellBlock(BufFile *file)
{
	return BufFilePosBlock(file->pos);
}

/*
 * BufFileHoldBlock
 *
 * BufFileUnholdBlock() 전까지 블록 'blkno'의 버퍼가 재사용되지 않게 한다; 풀은
 * 점유된 블록마다 버퍼 하나씩 늘어날 수 있다.  그 블록을 가진 버퍼가 없으면
 * 아무것도 점유하지 않고 false를 반환한다: 점유는 결코 읽지 않는다.  점유는
 * 블록 단위로 세며, 그 블록을 없애는 잘라내기만이 점유를 없앤다.
 */
bool
BufFileHoldBlock(BufFile *file, int64 blkno)
{
	int			i = BufFileFindBuffer(file, blkno);

	if (i < 0)
		return false;
	if (file->bufs[i].holds++ == 0)
	{
		file->nheld++;

		/* 스톤에도 캐시에도 두지 않으므로, 다른 블록이 이 버퍼를 못 가져간다 */
		if (!BufFileRemoveStone(file, blkno))
			BufFileLruRemove(file, i);
	}
	BufFileCheckPool(file);
	return true;
}

/*
 * BufFileUnholdBlock
 *
 * BufFileHoldBlock()이 블록 'blkno'에 건 점유를 내려놓는다.  마지막 점유가
 * 풀리면 블록은 가장 최근에 사용된 것으로 버퍼에 남는다.
 */
void
BufFileUnholdBlock(BufFile *file, int64 blkno)
{
	int			i = BufFileFindBuffer(file, blkno);

	Assert(i >= 0 && file->bufs[i].holds > 0);
	if (i >= 0 && file->bufs[i].holds > 0 && --file->bufs[i].holds == 0)
	{
		file->nheld--;
		BufFileLruAddHead(file, i);

		/*
		 * 걷기의 버퍼가 더는 리스트의 맨 앞이 아니므로, 다음 접근이 빠른
		 * 경로를 타지 않고 순서를 고치게 한다.
		 */
		if (file->lastbuf != i)
			file->lastbuf = -1;
	}
	BufFileCheckPool(file);
}

/*
 * BufFileReadAt
 *
 * 구성 파일 'fileno'의 'offset'에서부터 'dest'로 최대 'size' 바이트를 읽되, 그
 * 파일의 끝에서 멈춘다.  읽은 바이트 수를 반환하며, 아직 존재하지 않는 구성
 * 파일이면 0이다.  BufFile의 위치와 버퍼는 건드리지 않는다.
 */
static size_t
BufFileReadAt(BufFile *file, int fileno, pgoff_t offset, void *dest,
			  size_t size)
{
	File		thisfile;
	size_t		done = 0;

	if (fileno >= file->numFiles)
		return 0;
	thisfile = file->files[fileno];

	/*
	 * 호출자가 모자란 부분을 구멍으로 볼 수 있으므로, 읽기가 아무것도 반환하지
	 * 않을 때까지는 짧게 읽혔다고 해서 파일의 끝으로 보지 않는다.
	 */
	while (done < size)
	{
		instr_time	io_start;
		instr_time	io_time;
		ssize_t		rc;

		if (track_io_timing)
			INSTR_TIME_SET_CURRENT(io_start);
		else
			INSTR_TIME_SET_ZERO(io_start);

		rc = FileRead(thisfile,
					  (char *) dest + done,
					  size - done,
					  offset + done,
					  WAIT_EVENT_BUFFILE_READ);
		if (rc < 0)
			ereport(ERROR,
					(errcode_for_file_access(),
					 errmsg("could not read file \"%s\": %m",
							FilePathName(thisfile))));

		if (track_io_timing)
		{
			INSTR_TIME_SET_CURRENT(io_time);
			INSTR_TIME_ACCUM_DIFF(pgBufferUsage.temp_blk_read_time, io_time, io_start);
		}

		if (rc == 0)
			break;
		done += rc;
	}

	return done;
}

/*
 * BufFileReadLimit
 *
 * 읽기가 멈추는 곳: 데이터가 아직 버퍼에만 있을 수 있으므로, 디스크의 파일의
 * 끝이 아니라 논리 크기이다.  크기를 모르는 동안에는 여기서 한도가 없으며,
 * 읽기는 디스크의 파일이 끝나는 곳에서 멈춘다.
 */
static inline int64
BufFileReadLimit(BufFile *file)
{
	return file->size >= 0 ? file->size : PG_INT64_MAX;
}

/*
 * BufFileAddRange
 *
 * 범위 [*lo, *hi)를 [off, end)를 덮도록 넓힌다.  빈 범위는 어느 오프셋에나 있을
 * 수 있으므로, 넓히는 대신 교체한다.
 */
static inline void
BufFileAddRange(int *lo, int *hi, int off, int end)
{
	if (*lo == *hi)
	{
		*lo = off;
		*hi = end;
	}
	else
	{
		*lo = Min(*lo, off);
		*hi = Max(*hi, end);
	}
}

/*
 * BufFileCopyToBuffer
 *
 * 'n' 바이트를 버퍼의 'off' 위치로 복사하고, 버퍼의 더티 바이트에 더한다.
 * 'off'는, 버퍼에 유효한 바이트가 없는 경우가 아니면, 그 유효한 바이트와
 * 맞닿거나 겹쳐야 한다.
 */
static inline void
BufFileCopyToBuffer(BufFileBuffer *buf, int off, const void *src, int n)
{
	Assert(off + n <= BLCKSZ);
	Assert(buf->validlo == buf->validhi ||
		   (off <= buf->validhi && off + n >= buf->validlo));

	memcpy(buf->data + off, src, n);
	BufFileAddRange(&buf->validlo, &buf->validhi, off, off + n);
	BufFileAddRange(&buf->dirtylo, &buf->dirtyhi, off, off + n);
}

/*
 * BufFileFindBuffer
 *
 * 블록 'blkno'를 가진 버퍼의 인덱스를 반환하고, 없으면 -1을 반환한다.
 */
static inline int
BufFileFindBuffer(BufFile *file, int64 blkno)
{
	if (file->lastbuf >= 0 && file->bufs[file->lastbuf].blkno == blkno)
		return file->lastbuf;
	if (file->buckets == NULL)
		return -1;				/* 아직 버퍼 없음 */
	for (int i = file->buckets[blkno & file->bucketmask]; i >= 0;
		 i = file->bufs[i].bucketnext)
	{
		if (file->bufs[i].blkno == blkno)
			return i;
	}
	return -1;
}

/*
 * BufFileSetBlock
 *
 * 버퍼 'i'에 블록 'blkno'를 주고, 'blkno'가 -1이면 아무 블록도 주지 않으며,
 * 해시 체인을 최신으로 유지한다.  버퍼가 가지고 있던 블록에 대한 점유는
 * 없어지는데, 점유된 블록에 이런 일을 하는 것은 잘라내기뿐이며, 그 블록의
 * 스톤도 없어진다.  그러면 버퍼는 가장 최근에 사용된 것이 되고, 블록이 없으면
 * 가장 먼저 재사용될 것이 된다.
 */
static void
BufFileSetBlock(BufFile *file, int i, int64 blkno)
{
	BufFileBuffer *buf = &file->bufs[i];

	if (buf->blkno >= 0)
	{
		int		   *link = &file->buckets[buf->blkno & file->bucketmask];

		while (*link != i)
			link = &file->bufs[*link].bucketnext;
		*link = buf->bucketnext;
	}
	if (buf->holds > 0)
		file->nheld--;
	else if (buf->blkno < 0 || !BufFileRemoveStone(file, buf->blkno))
		BufFileLruRemove(file, i);
	buf->blkno = blkno;
	buf->holds = 0;
	buf->bucketnext = -1;
	if (blkno < 0)
		BufFileLruAddTail(file, i);
	else
	{
		int		   *head = &file->buckets[blkno & file->bucketmask];

		buf->bucketnext = *head;
		*head = i;
		BufFileLruAddHead(file, i);
	}
}

/*
 * BufFileLoad
 *
 * 블록 'blkno'의 바이트 [lo, hi)를 버퍼의 같은 자리로 읽어 들이고, 'lo'부터
 * 유효한 바이트 수를 반환한다.  논리 크기를 아는 동안에는 전부이며, 구멍과 크기
 * 너머의 바이트는 0으로 읽힌다.  그렇지 않으면 디스크의 파일이 가진 만큼이다.
 * 파일에서 무엇이든 읽었다면 *didread를 설정하여, 호출자가 그 블록을 한 번만
 * 세게 한다.
 */
static int
BufFileLoad(BufFile *file, BufFileBuffer *buf, int64 blkno, int lo, int hi,
			bool *didread)
{
	int64		start = BufFileBlockStart(blkno);
	int			ondisk = (int) Max(lo, Min(hi, BufFileReadLimit(file) - start));
	size_t		nread = 0;

	if (ondisk > lo)
	{
		nread = BufFileReadAt(file, BufFilePosFile(start),
							  BufFilePosOffset(start) + lo, buf->data + lo,
							  ondisk - lo);
		if (nread > 0)
			*didread = true;
	}
	if (file->size < 0)
		return (int) nread;
	memset(buf->data + lo + nread, 0, hi - lo - nread);
	return hi - lo;
}

/*
 * BufFileLoadForRead
 *
 * 읽기를 위해, 버퍼가 맡은 블록의 앞쪽이나 뒤쪽 끝에서 버퍼에 빠진 부분을 논리
 * 크기까지(또는 논리 크기를 아직 모르는 동안에는 디스크의 파일이 가진 만큼)
 * 채운다.  이미 유효한 바이트는 파일보다 새로울 수 있으므로 다시 읽지 않는다.
 */
static void
BufFileLoadForRead(BufFile *file, BufFileBuffer *buf)
{
	int64		start = BufFileBlockStart(buf->blkno);
	int			want = (int) Min(BLCKSZ, BufFileReadLimit(file) - start);
	bool		didread = false;

	if (buf->validlo == buf->validhi)
		buf->validlo = buf->validhi = 0;
	if (buf->validlo > 0)
	{
		/* 블록의 시작 부분을 빼놓는 것은 쓰기뿐이며, 쓰기는 크기를 안다 */
		Assert(file->size >= 0);
		(void) BufFileLoad(file, buf, buf->blkno, 0, buf->validlo, &didread);
		buf->validlo = 0;
	}
	if (buf->validhi < want)
		buf->validhi += BufFileLoad(file, buf, buf->blkno, buf->validhi, want,
									&didread);
	if (didread)
		pgBufferUsage.temp_blks_read++;
}

/*
 * BufFileAddBuffer
 *
 * 아무 블록도 없는 버퍼를 풀에 추가하고, 그 인덱스를 반환한다.
 */
static int
BufFileAddBuffer(BufFile *file)
{
	BufFileBuffer *buf;
	char	   *data;
	int			i;

	/*
	 * 배열을 먼저 늘리고 데이터는 마지막에 할당하여, 실패하더라도 풀은 사용할
	 * 수 있고 참조되지 않는 것은 남지 않게 한다.  임시 파일은 direct I/O를 쓰지
	 * 않으므로 데이터에 정렬 패딩이 필요 없다.
	 */
	if (file->buckets == NULL || file->nbufs > file->bucketmask)
		BufFileRehash(file);
	if (file->bufs == NULL)
		file->bufs = MemoryContextAlloc(file->context, sizeof(BufFileBuffer));
	else
		file->bufs = repalloc_array(file->bufs, BufFileBuffer,
									file->nbufs + 1);
	data = MemoryContextAlloc(file->context, BLCKSZ);
	i = file->nbufs++;
	buf = &file->bufs[i];
	buf->blkno = -1;
	buf->validlo = buf->validhi = 0;
	buf->dirtylo = buf->dirtyhi = 0;
	buf->holds = 0;
	buf->bucketnext = -1;
	buf->data = data;
	BufFileLruAddTail(file, i);
	return i;
}

/*
 * BufFileTakeBuffer
 *
 * 어느 버퍼도 가지지 않은 블록에 내줄 버퍼를, 간직할 가치가 가장 적은 것부터
 * 고른다: 걷기가 있는 블록이 아닌 스톤 중 가장 오래된 것; 블록이 없는 버퍼;
 * 풀이 커질 수 있으면 새 버퍼; 캐시에서 가장 오래전에 사용된 버퍼.  점유되지
 * 않은 버퍼 한도가 하나일 때처럼 이 중 아무것도 없으면, 걷기가 있는 스톤이다.
 */
static int
BufFileTakeBuffer(BufFile *file)
{
	int			tail = file->lrutail;

	for (int k = 0; k < file->nstones; k++)
	{
		if (file->stones[k] != file->walkblk)
		{
			int			i = BufFileFindBuffer(file, file->stones[k]);

			Assert(i >= 0 && file->bufs[i].holds == 0);
			return i;
		}
	}

	/* 풀이 커질 수 있고 리스트 맨 뒤에 빈 버퍼가 없으면 하나를 추가한다 */
	if (file->nbufs < file->nheld + file->maxunheld &&
		(tail < 0 || file->bufs[tail].blkno >= 0))
		return BufFileAddBuffer(file);
	if (tail >= 0)
		return tail;
	Assert(BufFileIsStone(file, file->walkblk));
	return BufFileFindBuffer(file, file->walkblk);
}

/*
 * BufFileGetBuffer
 *
 * 블록 'blkno'를 가진 버퍼를 반환하고, 가진 버퍼가 없으면 그 블록을 위해 하나를
 * 가져오며, 걷기를 그리로 옮긴다.  읽기의 경우, 반환 시 버퍼는 바이트
 * [off, end)를 파일이 가진 만큼 가지고 있다.  쓰기의 경우 호출자가 버퍼를
 * 채운다.  다른 블록에서 가져온 버퍼는 더티이면 먼저 내려쓴다.
 */
static BufFileBuffer *
BufFileGetBuffer(BufFile *file, int64 blkno, int off, int end, bool write)
{
	int			i = BufFileFindBuffer(file, blkno);
	int64		from = file->walkblk;
	BufFileBuffer *buf;

	/* 걷기는 점프한 뒤 돌아올 수 있으므로, 그 블록을 캐시에 남긴다 */
	if (blkno < from - 1 || blkno > from + 1)
		BufFileDropStone(file, from);

	if (i < 0)
	{
		i = BufFileTakeBuffer(file);
		buf = &file->bufs[i];
		BufFileFlushBuffer(file, buf);

		/* 아래의 읽어 들이기가 실패하면 옛 내용이 유효해 보여서는 안 된다 */
		BufFileSetBlock(file, i, blkno);
		buf->validlo = buf->validhi = 0;

		/* 걷기가 버퍼를 가져와 담은 블록은 걷기 자신의 것이다 */
		if (file->use_stones)
			BufFileAddStone(file, blkno);
	}
	else if (BufFileIsStone(file, blkno))
	{
		/* 스톤으로 되돌아오면 그 스톤이 가장 새 것이 된다 */
		if (blkno != from)
			BufFileAddStone(file, blkno);
	}
	else if (file->bufs[i].holds == 0 && file->lruhead != i)
	{
		BufFileLruRemove(file, i);
		BufFileLruAddHead(file, i);
	}

	file->walkblk = blkno;
	file->lastbuf = i;
	buf = &file->bufs[i];
	BufFileCheckPool(file);

	/* 쓰기는 곧 바이트를 덮어쓰므로 아무것도 읽어 들이지 않는다 */
	if (!write && (off < buf->validlo || end > buf->validhi))
		BufFileLoadForRead(file, buf);
	return buf;
}

/*
 * BufFileFillGap
 *
 * 버퍼의 유효한 바이트와 닿지 않는 [off, end)에 쓰기 전에, 그 둘 사이의 공간을
 * 채운다.  버퍼는 종류마다 범위를 하나씩만 가지므로, 채우지 않으면 사이에 남은
 * 쓰레기가 읽히거나 파일에 쓰이게 된다.
 */
static void
BufFileFillGap(BufFile *file, BufFileBuffer *buf, int off, int end)
{
	bool		didread = false;

	if (buf->validlo == buf->validhi)
		return;
	if (off > buf->validhi)
	{
		(void) BufFileLoad(file, buf, buf->blkno, buf->validhi, off, &didread);
		buf->validhi = off;
	}
	else if (end < buf->validlo)
	{
		(void) BufFileLoad(file, buf, buf->blkno, end, buf->validlo, &didread);
		buf->validlo = end;
	}
	if (didread)
		pgBufferUsage.temp_blks_read++;
}

/*
 * BufFileDirectRunEnd
 *
 * 블록 경계인 'start'부터 'end'까지에서, 한 번의 읽기로 파일에서 곧바로 가져올
 * 수 있는 온전한 블록들의 끝.  버퍼에 있는 블록은 파일보다 새로울 수 있으므로
 * 그 앞에서 멈추고, 구성 파일의 끝에서도 멈춘다.  'start'의 블록은 호출자가
 * 이미 확인했다.
 */
static int64
BufFileDirectRunEnd(BufFile *file, int64 start, int64 end)
{
	int64		segend = BufFileLogicalPos((int64) BufFilePosFile(start) + 1, 0);
	int64		stop = start + BLCKSZ;

	while (stop + BLCKSZ <= end && stop < segend &&
		   BufFileFindBuffer(file, stop / BLCKSZ) < 0)
		stop += BLCKSZ;
	return stop;
}

/*
 * BufFileReadBlocks
 *
 * 어떤 버퍼에도 없고 하나의 구성 파일 안에 있는 온전한 블록 [start, stop)을
 * 곧바로 'dest'로 읽되 파일의 논리적 끝에서 멈추고, 읽은 바이트 수를 반환하며,
 * 크기를 알고 있으면 그 수는 적어도 1이다.  구멍은 0으로 읽힌다; 크기를 아직
 * 모르는 동안에는 디스크의 파일이 끝나는 곳에서 읽기가 멈춘다.
 */
static size_t
BufFileReadBlocks(BufFile *file, int64 start, int64 stop, void *dest)
{
	size_t		want;
	size_t		nread;

	Assert(start % BLCKSZ == 0 && start < BufFileReadLimit(file));

	want = Min(stop, BufFileReadLimit(file)) - start;
	nread = BufFileReadAt(file, BufFilePosFile(start), BufFilePosOffset(start),
						  dest, want);
	pgBufferUsage.temp_blks_read += (nread + BLCKSZ - 1) / BLCKSZ;
	if (file->size < 0)
		return nread;
	if (nread < want)
		memset((char *) dest + nread, 0, want - nread);
	return want;
}

/*
 * BufFileKnownSize
 *
 * 논리 크기.  읽기 전용으로 연 파일을 차례로 읽는 데는 필요 없으므로, 그런
 * 파일에서는 처음 요청될 때 디스크에서 가져온다.
 */
static int64
BufFileKnownSize(BufFile *file)
{
	if (file->size < 0)
		file->size = BufFileDiskSize(file);
	return file->size;
}

/*
 * 하나의 구성 파일 안에 있는 'nbytes'를 논리 오프셋 'start'에 쓴다.  이것이 그
 * 파일의 첫 데이터이면 여기서 그 파일을 추가한다.
 */
static void
BufFileWriteAt(BufFile *file, int64 start, const void *src, size_t nbytes)
{
	int			fileno = BufFilePosFile(start);
	pgoff_t		offset = BufFilePosOffset(start);
	size_t		done = 0;
	File		thisfile;

	Assert(BufFilePosFile(start + nbytes - 1) == fileno);

	while (fileno >= file->numFiles)
		extendBufFile(file);
	thisfile = file->files[fileno];

	while (done < nbytes)
	{
		instr_time	io_start;
		instr_time	io_time;
		ssize_t		rc;

		if (track_io_timing)
			INSTR_TIME_SET_CURRENT(io_start);
		else
			INSTR_TIME_SET_ZERO(io_start);

		rc = FileWrite(thisfile,
					   (const char *) src + done,
					   nbytes - done,
					   offset + done,
					   WAIT_EVENT_BUFFILE_WRITE);
		if (rc <= 0)
			ereport(ERROR,
					(errcode_for_file_access(),
					 errmsg("could not write to file \"%s\": %m",
							FilePathName(thisfile))));

		if (track_io_timing)
		{
			INSTR_TIME_SET_CURRENT(io_time);
			INSTR_TIME_ACCUM_DIFF(pgBufferUsage.temp_blk_write_time, io_time, io_start);
		}

		done += rc;
	}
}

/*
 * BufFileFlushBuffer
 *
 * 버퍼의 더티 바이트만 내려쓴다.  나머지는 파일에서 읽은 적이 없을 수 있다.
 */
static void
BufFileFlushBuffer(BufFile *file, BufFileBuffer *buf)
{
	if (buf->dirtylo == buf->dirtyhi)
		return;

	BufFileWriteAt(file, BufFileBlockStart(buf->blkno) + buf->dirtylo,
				   buf->data + buf->dirtylo, buf->dirtyhi - buf->dirtylo);
	pgBufferUsage.temp_blks_written++;
	buf->dirtylo = buf->dirtyhi = 0;
}

/*
 * BufFileRead variants
 *
 * Like fread() except we assume 1-byte element size and report I/O errors via
 * ereport().
 *
 * If 'exact' is true, then an error is also raised if the number of bytes
 * read is not exactly 'size' (no short reads).  If 'exact' and 'eofOK' are
 * true, then reading zero bytes is ok.
 */
static size_t
BufFileReadCommon(BufFile *file, void *ptr, size_t size, bool exact, bool eofOK)
{
	size_t		start_size = size;
	size_t		nread = 0;
	size_t		nthistime;

	/* 마지막으로 사용된 버퍼가 요청 전체를 가지고 있는 경우가 많다 */
	if (file->lastbuf >= 0)
	{
		BufFileBuffer *buf = &file->bufs[file->lastbuf];
		int64		off = file->pos - BufFileBlockStart(buf->blkno);

		Assert(file->size < 0 || buf->validlo == buf->validhi ||
			   BufFileBlockStart(buf->blkno) + buf->validhi <= file->size);
		if (off >= buf->validlo && off + (int64) size <= buf->validhi)
		{
			memcpy(ptr, buf->data + off, size);
			file->pos += size;
			return size;
		}
	}

	while (size > 0 && file->pos < BufFileReadLimit(file))
	{
		int64		blkno = file->pos / BLCKSZ;
		int			off = (int) (file->pos - BufFileBlockStart(blkno));

		/*
		 * 요청이 일부만 덮는 블록은 앞이나 뒤에 오는 것과 공유되며, 그것은
		 * 다음에 읽힐 가능성이 높으므로, 그 블록은 버퍼를 거친다.
		 */
		if (off == 0 && size >= BLCKSZ &&
			BufFileFindBuffer(file, blkno) < 0)
		{
			nthistime = BufFileReadBlocks(file, file->pos,
										  BufFileDirectRunEnd(file, file->pos,
															  file->pos + (int64) size),
										  ptr);
			if (nthistime == 0)
				break;			/* 크기를 모르는 파일의 끝 */
			BufFilePassBlocks(file, blkno,
							  (file->pos + (int64) nthistime - 1) / BLCKSZ);
		}
		else
		{
			BufFileBuffer *buf;
			int			end = off + (int) Min(size, (size_t) (BLCKSZ - off));

			end = (int) Min(end, BufFileReadLimit(file) - BufFileBlockStart(blkno));
			buf = BufFileGetBuffer(file, blkno, off, end, false);
			end = Min(end, buf->validhi);
			if (end <= off)
				break;			/* 크기를 모르는 파일의 끝 */
			nthistime = end - off;
			memcpy(ptr, buf->data + off, nthistime);
		}

		file->pos += nthistime;
		ptr = (char *) ptr + nthistime;
		size -= nthistime;
		nread += nthistime;
	}

	if (exact &&
		(nread != start_size && !(nread == 0 && eofOK)))
		ereport(ERROR,
				errcode_for_file_access(),
				file->name ?
				errmsg("could not read from file set \"%s\": read only %zu of %zu bytes",
					   file->name, nread, start_size) :
				errmsg("could not read from temporary file: read only %zu of %zu bytes",
					   nread, start_size));

	return nread;
}

/*
 * Legacy interface where the caller needs to check for end of file or short
 * reads.
 */
size_t
BufFileRead(BufFile *file, void *ptr, size_t size)
{
	return BufFileReadCommon(file, ptr, size, false, false);
}

/*
 * Require read of exactly the specified size.
 */
void
BufFileReadExact(BufFile *file, void *ptr, size_t size)
{
	BufFileReadCommon(file, ptr, size, true, false);
}

/*
 * Require read of exactly the specified size, but optionally allow end of
 * file (in which case 0 is returned).
 */
size_t
BufFileReadMaybeEOF(BufFile *file, void *ptr, size_t size, bool eofOK)
{
	return BufFileReadCommon(file, ptr, size, true, eofOK);
}

/*
 * 파일이 끝나는 세그먼트부터, 세그먼트를 시작하는 'end' 앞까지 모든
 * 세그먼트를 꽉 찬 길이로 만든다.  나중에 읽기 전용으로 열면 읽기가 짧은
 * 세그먼트에서 멈추기 때문이다.  마지막 바이트만 쓰므로 나머지는 0으로 읽히며
 * 희소할 수 있지만, fd.c는 꽉 찬 길이를 temp_file_limit에 반영한다.
 */
static void
BufFileFillSegments(BufFile *file, int64 end)
{
	char		zero = 0;

	Assert(BufFilePosOffset(end) == 0);

	for (int fileno = BufFilePosFile(file->size);
		 fileno < BufFilePosFile(end); fileno++)
	{
		/* 그곳에는 버퍼를 포함해 아무것도 쓰인 적이 없다 */
		Assert(BufFileLogicalPos(fileno + 1, 0) - 1 >= file->size);
		CHECK_FOR_INTERRUPTS();

		while (fileno >= file->numFiles)
			extendBufFile(file);
		if (FileWrite(file->files[fileno], &zero, 1,
					  MAX_PHYSICAL_FILESIZE - 1,
					  WAIT_EVENT_BUFFILE_WRITE) != 1)
			ereport(ERROR,
					(errcode_for_file_access(),
					 errmsg("could not write to file \"%s\": %m",
							FilePathName(file->files[fileno]))));
	}
}

/*
 * BufFileCopyToBuffers
 *
 * 'src'에서 온전한 블록 [start, start + n)을 파일에 바로 쓴 뒤, 그중 어느
 * 것이든 가진 버퍼를 같게 한다.  옛 내용이 남으면 나중에 읽히거나 새 내용을
 * 덮어쓴다.
 */
static void
BufFileCopyToBuffers(BufFile *file, int64 start, const char *src, int64 n)
{
	for (int64 blkno = start / BLCKSZ; blkno < (start + n) / BLCKSZ; blkno++)
	{
		int			i = BufFileFindBuffer(file, blkno);

		if (i >= 0)
		{
			BufFileBuffer *buf = &file->bufs[i];

			memcpy(buf->data, src + (blkno * BLCKSZ - start), BLCKSZ);
			buf->validlo = 0;
			buf->validhi = BLCKSZ;
			buf->dirtylo = buf->dirtyhi = 0;
		}
	}
}

/*
 * BufFileWrite
 *
 * Like fwrite() except we assume 1-byte element size and report errors via
 * ereport().
 */
void
BufFileWrite(BufFile *file, const void *ptr, size_t size)
{
	size_t		nthistime;
	int64		segstart;

	if (file->readOnly)
		elog(ERROR, "cannot write to read-only BufFile");
	Assert(file->size >= 0);

	/*
	 * 빠른 경로: 쓰기가 마지막으로 사용된 버퍼의 블록 안에 들어가고, 그
	 * 유효한 바이트 바로 뒤에서 시작하므로 그 끝만 옮긴다.
	 */
	if (file->lastbuf >= 0 && size > 0)
	{
		BufFileBuffer *buf = &file->bufs[file->lastbuf];
		int64		off = file->pos - BufFileBlockStart(buf->blkno);

		if (off == buf->validhi && size <= (size_t) (BLCKSZ - off))
		{
			memcpy(buf->data + off, ptr, size);
			if (buf->dirtylo == buf->dirtyhi)
				buf->dirtylo = (int) off;
			buf->validhi = buf->dirtyhi = (int) (off + size);
			file->pos += size;
			file->size = Max(file->size, file->pos);
			return;
		}
	}

	/*
	 * 쓰는 세그먼트 앞의 모든 세그먼트는 꽉 찬 길이를 가져야 한다
	 * (BufFileFillSegments 참조).
	 */
	segstart = BufFileLogicalPos(BufFilePosFile(file->pos), 0);
	if (size > 0 && file->size < segstart)
		BufFileFillSegments(file, segstart);

	while (size > 0)
	{
		int64		blkno = file->pos / BLCKSZ;
		int			off = (int) (file->pos - BufFileBlockStart(blkno));

		if (off == 0 && size >= BLCKSZ)
		{
			int64		segend = BufFileLogicalPos((int64) BufFilePosFile(file->pos) + 1,
												   0);
			int64		stop = file->pos + (int64) (size - size % BLCKSZ);

			/*
			 * 온전한 블록을 세그먼트 끝까지 곧바로 파일에 쓴다.  그런 다음
			 * 그중 어느 것이든 가진 버퍼는 파일과 일치해야 한다.
			 */
			stop = Min(stop, segend);
			nthistime = stop - file->pos;
			BufFileWriteAt(file, file->pos, ptr, nthistime);
			pgBufferUsage.temp_blks_written += nthistime / BLCKSZ;
			BufFileCopyToBuffers(file, file->pos, ptr, nthistime);
			BufFilePassBlocks(file, blkno,
							  (file->pos + (int64) nthistime) / BLCKSZ - 1);
		}
		else
		{
			BufFileBuffer *buf;

			nthistime = Min(size, BLCKSZ - off);
			buf = BufFileGetBuffer(file, blkno, off, off + (int) nthistime,
								   true);
			BufFileFillGap(file, buf, off, off + (int) nthistime);
			BufFileCopyToBuffer(buf, off, ptr, (int) nthistime);
		}

		file->pos += nthistime;
		file->size = Max(file->size, file->pos);
		ptr = (const char *) ptr + nthistime;
		size -= nthistime;
	}
}

/*
 * BufFileFlush
 *
 * Like fflush(), except that I/O errors are reported with ereport().
 */
static void
BufFileFlush(BufFile *file)
{
	for (int i = 0; i < file->nbufs; i++)
		BufFileFlushBuffer(file, &file->bufs[i]);
}

/*
 * BufFileSeekPos
 *
 * fseek()와 같지만, 논리 파일 안의 바이트 오프셋을 받는다.  데이터를 읽거나
 * 쓰지 않는다.  끝을 넘는 위치는 BUFFILE_MAX_POS까지 허용된다.  그곳에서
 * 읽기는 아무것도 얻지 못하고, 쓰기는 구멍을 남긴다.
 *
 * 결과는 정상이면 0이고, 위치가 음수가 되거나 그 한도를 넘으면 EOF이며,
 * 이때 논리 위치는 움직이지 않는다.
 */
int
BufFileSeekPos(BufFile *file, int64 offset, int whence)
{
	int64		newPos;

	switch (whence)
	{
		case SEEK_SET:
			newPos = offset;
			break;
		case SEEK_CUR:
			if (pg_add_s64_overflow(file->pos, offset, &newPos))
				return EOF;
			break;
		case SEEK_END:
			if (pg_add_s64_overflow(BufFileKnownSize(file), offset, &newPos))
				return EOF;
			break;
		default:
			elog(ERROR, "invalid whence: %d", whence);
			return EOF;
	}
	if (newPos < 0 || newPos > BUFFILE_MAX_POS)
		return EOF;

	/* Seek is OK! */
	file->pos = newPos;
	return 0;
}

/*
 * BufFileSeek
 *
 * BufFileSeekPos()와 같지만, 절대 위치를 세그먼트 번호와 그 안의 오프셋으로
 * 받는다.  상대 seek은 오프셋만 사용하고, 끝으로의 seek은 둘 다 무시한다.
 * 코어 밖 호출자를 위해 남겨 둔다.
 */
int
BufFileSeek(BufFile *file, int fileno, pgoff_t offset, int whence)
{
	switch (whence)
	{
		case SEEK_SET:
			{
				int64		pos;

				if (fileno < 0 ||
					pg_add_s64_overflow(BufFileLogicalPos(fileno, 0), offset,
										&pos))
					return EOF;
				return BufFileSeekPos(file, pos, SEEK_SET);
			}
		case SEEK_END:
			return BufFileSeekPos(file, 0, SEEK_END);
		default:
			return BufFileSeekPos(file, offset, whence);
	}
}

/*
 * BufFileTellPos
 *
 * ftell()과 같다: 논리 파일의 시작으로부터의 바이트 단위 위치이다.
 */
int64
BufFileTellPos(BufFile *file)
{
	return file->pos;
}

/*
 * BufFileTell
 *
 * BufFileTellPos()와 같지만, 세그먼트 번호와 그 안의 오프셋으로 나타낸다.
 * 오프셋은 항상 MAX_PHYSICAL_FILESIZE보다 작다: 꽉 찬 세그먼트의 끝은 다음
 * 세그먼트의 시작으로 보고되며, 그 세그먼트는 아직 존재하지 않을 수 있다.
 * 코어 밖 호출자를 위해 남겨 둔다.
 */
void
BufFileTell(BufFile *file, int *fileno, pgoff_t *offset)
{
	*fileno = BufFilePosFile(file->pos);
	*offset = BufFilePosOffset(file->pos);
}

/*
 * BufFileSeekBlock --- block-oriented seek
 *
 * 파일의 n번째 BLCKSZ 크기 블록의 시작으로 절대 seek을 수행한다.
 *
 * Result is 0 if OK, EOF if not.  Logical position is not moved if an
 * impossible seek is attempted.
 */
int
BufFileSeekBlock(BufFile *file, int64 blknum)
{
	int64		pos;

	if (pg_mul_s64_overflow(blknum, BLCKSZ, &pos))
		return EOF;
	return BufFileSeekPos(file, pos, SEEK_SET);
}

/*
 * 주어진 BufFile의 논리 크기를 바이트 단위로 반환하며, 아직 버퍼에 있는
 * 데이터와 모든 구멍을 포함한다.  실패하면 ereport()한다.
 */
int64
BufFileSize(BufFile *file)
{
	return BufFileKnownSize(file);
}

/*
 * 디스크의 파일 크기로, 마지막 물리 파일의 크기로부터 구한다.  실패하면
 * ereport()한다.  호출자에게 더티 버퍼가 없어야 한다; 덧붙이기의 대상은
 * BufFileAppend()가 크기를 설정한다.
 */
static int64
BufFileDiskSize(BufFile *file)
{
	int64		lastFileSize;

	lastFileSize = FileSize(file->files[file->numFiles - 1]);
	if (lastFileSize < 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not determine size of temporary file \"%s\" from BufFile \"%s\": %m",
						FilePathName(file->files[file->numFiles - 1]),
						file->name)));

	return BufFileLogicalPos(file->numFiles - 1, lastFileSize);
}

/*
 * Append the contents of the source file to the end of the target file.
 *
 * Note that operation subsumes ownership of underlying resources from
 * "source".  Caller should never call BufFileClose against source having
 * called here first.  Resource owners for source and target must match,
 * too.
 *
 * This operation works by manipulating lists of segment files, so the
 * file content is always appended at a MAX_PHYSICAL_FILESIZE-aligned
 * boundary, typically creating empty holes before the boundary.
 * 이 영역에는 의미 있는 데이터가 없으며 0으로 읽힌다.  대상은 읽기 전용이
 * 된다.
 *
 * Returns the block number within target where the contents of source
 * begins.  Caller should apply this as an offset when working off block
 * positions that are in terms of the original BufFile space.
 */
int64
BufFileAppend(BufFile *target, BufFile *source)
{
	int64		startBlock;
	int			newNumFiles;
	int			i;

	Assert(source->readOnly);

	if (target->resowner != source->resowner)
		elog(ERROR, "could not append BufFile with non-matching resource owner");

	/* 버퍼링된 데이터의 세그먼트는 다른 것이 뒤따르기 전에 존재해야 한다 */
	BufFileFlush(target);
	(void) BufFileKnownSize(target);

	/* 뒤따르는 세그먼트는 원본의 것이며, 원본은 읽기 전용이다 */
	target->readOnly = true;

	startBlock = (int64) target->numFiles * BUFFILE_SEG_SIZE;
	newNumFiles = target->numFiles + source->numFiles;

	target->files = repalloc_array(target->files, File, newNumFiles);
	for (i = target->numFiles; i < newNumFiles; i++)
		target->files[i] = source->files[i - target->numFiles];
	target->size = BufFileLogicalPos(target->numFiles, 0) +
		BufFileKnownSize(source);
	target->numFiles = newNumFiles;

	return startBlock;
}

/*
 * BufFileTruncatePos
 *
 * BufFile을 주어진 크기로 자른다.
 */
void
BufFileTruncatePos(BufFile *file, int64 size)
{
	/* 남는 마지막 구성 파일과 그 파일이 끝나는 곳 */
	int			fileno = size > 0 ? BufFilePosFile(size - 1) : 0;
	pgoff_t		offset = (pgoff_t) (size - BufFileLogicalPos(fileno, 0));

	Assert(!file->readOnly);
	Assert(size >= 0 && (file->fileset != NULL || size <= file->size));

	/*
	 * 아직 쓰지 않은 데이터를 내려쓰되, 나중에 다른 곳에서 열 수 있는
	 * fileset의 파일만 그렇게 한다.  임시 파일은 실패한 쓰기를 되돌리려고
	 * 자를 수 있는데, 여기서 쓰면 같은 이유로 실패할 수 있다.
	 */
	if (file->fileset != NULL)
		BufFileFlush(file);

	/* 버퍼가 size 너머에 가진 것을 버린다 */
	for (int i = 0; i < file->nbufs; i++)
	{
		BufFileBuffer *buf = &file->bufs[i];
		int64		keep;

		if (buf->blkno < 0)
			continue;
		keep = size - BufFileBlockStart(buf->blkno);
		if (keep <= 0)
		{
			BufFileSetBlock(file, i, -1);
			buf->validlo = buf->validhi = 0;
			buf->dirtylo = buf->dirtyhi = 0;
			if (file->lastbuf == i)
				file->lastbuf = -1;
			continue;
		}
		buf->validhi = Min(buf->validhi, keep);
		buf->validlo = Min(buf->validlo, buf->validhi);
		buf->dirtyhi = Min(buf->dirtyhi, keep);
		if (buf->dirtylo >= buf->dirtyhi)
			buf->dirtylo = buf->dirtyhi = 0;
	}

	/* size 너머의 구성 파일을 삭제한다 */
	while (file->numFiles - 1 > fileno)
	{
		FileClose(file->files[--file->numFiles]);
		if (file->fileset != NULL)
		{
			char		segment_name[MAXPGPATH];

			FileSetSegmentName(segment_name, file->name, file->numFiles);
			if (!FileSetDelete(file->fileset, segment_name, true))
				ereport(ERROR,
						(errcode_for_file_access(),
						 errmsg("could not delete fileset \"%s\": %m",
								segment_name)));
		}
	}

	/* 데이터가 아직 버퍼에만 있어 더 짧은 경우가 아니면 마지막 것을 자른다 */
	if (fileno < file->numFiles)
	{
		pgoff_t		ondisk = FileSize(file->files[fileno]);

		if ((file->fileset != NULL || ondisk < 0 || ondisk > offset) &&
			FileTruncate(file->files[fileno], offset,
						 WAIT_EVENT_BUFFILE_TRUNCATE) < 0)
			ereport(ERROR,
					(errcode_for_file_access(),
					 errmsg("could not truncate file \"%s\": %m",
							FilePathName(file->files[fileno]))));
	}

	file->size = size;
	file->pos = Min(file->pos, size);
	BufFileCheckPool(file);
}

/*
 * BufFileTruncatePos()와 같지만, 크기를 세그먼트 번호와 그 안의 오프셋으로
 * 받는다.  코어 밖 호출자를 위해 남겨 둔다.
 */
void
BufFileTruncateFileSet(BufFile *file, int fileno, pgoff_t offset)
{
	Assert(file->fileset != NULL && fileno >= 0);
	BufFileTruncatePos(file, BufFileLogicalPos(fileno, offset));
}
