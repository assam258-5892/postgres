/*-------------------------------------------------------------------------
 *
 * buffile.c
 *	  큰 버퍼링된 임시 파일의 관리.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/backend/storage/file/buffile.c
 *
 * NOTES:
 *
 * BufFile은 (fd.c가 관리하는) 가상 File 위에서 stdio를 매우 불완전하게 흉내
 * 낸다. 현재는 stdio의 버퍼링된 I/O 측면만 지원한다: 저수준 File의 읽기나
 * 쓰기는 버퍼가 채워지거나 내려쓰일 때만 일어난다. 가상 File에 접근하는 빈도를
 * 줄이면 파일 디스크립터 열기/닫기의 "thrashing"이 줄어들므로, 이는 일반 커널
 * 파일보다 가상 File에서 훨씬 더 큰 이득이다. 읽기나 쓰기가 덮는 온전한 블록은
 * 곧바로 파일과 호출자의 메모리 사이를 오간다. 버퍼에 있는 블록이면 읽기는
 * 대신 그 버퍼에서 가져오고, 쓰기는 그 버퍼에도 복사한다. 마지막으로 사용된
 * 버퍼의 블록 하나를 쓰는 쓰기는 그 버퍼로만 들어간다. 따라서 블록 경계에서
 * 온전한 블록 단위로만 읽고 쓰는 파일은 버퍼를 전혀 할당하지 않는다.
 *
 * 읽기와 쓰기는 버퍼 풀을 공유한다. 각 버퍼는 한 블록을 위한 것이며, 두
 * 버퍼가 같은 블록을 가지는 일은 없다. 쓴 데이터는 버퍼가 재사용되거나 파일이
 * 디스크에 완전해야 할 때까지 버퍼에 머문다. BufFileHoldBlock()으로 점유된
 * 블록은 자기 버퍼를 유지한다. 풀에 없는 블록은, 풀의 버퍼가 점유된 블록 수와
 * 여분 버퍼 수를 더한 것보다 적은 동안 새 버퍼를 받는다. 여분 버퍼 수는
 * 파일이 만들어질 때의 temp_file_extra_buffers이다(BufFileLimitBuffers()도
 * 참조). 그렇지 않으면 블록이 점유되지 않은 버퍼 중 가장 오래전에 사용된
 * 버퍼를 가져간다. 버퍼는 어떤 work_mem 예산에도 계산에 넣지 않는다.
 *
 * temp_blks_read는 파일에서 블록의 일부라도 읽는 호출마다 그 블록을 한 번
 * 계산에 넣고, temp_blks_written은 내려쓴 버퍼마다 또는 곧바로 쓴 온전한
 * 블록마다 한 번 계산에 넣는다.
 *
 * BufFile 구조체는 palloc()으로 할당되므로 쿼리/트랜잭션 끝에서 자동으로
 * 사라진다는 점에 유의하라. 기반 가상 File은 OpenTemporaryFile로 만들어지므로,
 * 처리가 ereport(ERROR)로 중단되더라도 파일의 모든 자원은 확실히 정리된다.
 * 필요한 자료 구조는 BufFile이 생성될 때 현재였던 palloc 컨텍스트에 만들어지며,
 * 임시 파일 같은 외부 자원은 그 시점에 현재였던 ResourceOwner가 소유한다.
 *
 * BufFile은 OS 파일 크기 한도를 넘는 임시 파일도 (여러 fd.c 임시 파일을 열어)
 * 지원한다. 이는 대량의 데이터에 대한 정렬과 해시 조인에 필수적인 기능이다.
 *
 * BufFile은 병렬 실행을 위한 기반으로서 다른 백엔드와 공유할 수 있는 임시
 * 파일을 지원한다. 그런 파일은 모든 참여자가 연결된 SharedFileSet의 멤버로
 * 생성되어야 한다.
 *
 * BufFile은 해당 파일이 트랜잭션을 넘어 유지되어야 하고 여러 번 열고 닫아야 할
 * 때 단일 백엔드가 사용할 수 있는 임시 파일도 지원한다. 그런 파일은 FileSet의
 * 멤버로 생성되어야 한다.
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
 * BufFile을 RELSEG_SIZE와 관계없이 기가바이트 크기의 세그먼트로 나눈다. 큰
 * BufFile이 가능하면 여러 테이블스페이스에 걸쳐 분산되기를 원하기 때문이다.
 */
#define BUFFILE_SEG_SHIFT		30
#define MAX_PHYSICAL_FILESIZE	((pgoff_t) 1 << BUFFILE_SEG_SHIFT)
#define BUFFILE_SEG_SIZE		(MAX_PHYSICAL_FILESIZE / BLCKSZ)

/* 버퍼는 한 블록 길이이므로 세그먼트에 걸치는 일이 없다 */
StaticAssertDecl(MAX_PHYSICAL_FILESIZE % BLCKSZ == 0,
				 "BufFile segment size must be a multiple of BLCKSZ");

/*
 * 위치는 세그먼트를 차례로 이어 놓은 논리 파일 안의 바이트 오프셋으로
 * 유지한다.  위치는 결코 음수가 아니며, 세그먼트 번호도 마찬가지다.
 */
#define BufFileLogicalPos(fileno, offset) \
	(((int64) (fileno) << BUFFILE_SEG_SHIFT) + (offset))
#define BufFilePosFile(lpos)	((int) ((lpos) >> BUFFILE_SEG_SHIFT))
#define BufFilePosOffset(lpos)	((pgoff_t) ((lpos) & (MAX_PHYSICAL_FILESIZE - 1)))
#define BufFileBlockStart(blkno)	((int64) (blkno) * BLCKSZ)

/* 세그먼트 번호가 int에 들어가도록 정한 가장 먼 위치 */
#define BUFFILE_MAX_POS		BufFileLogicalPos(INT_MAX, 0)

/* GUC: BufFile이 점유된 블록의 버퍼 외에 더 할당할 수 있는 여분 버퍼 수 */
int			temp_file_extra_buffers = 1;

/*
 * 풀의 버퍼 하나.  블록 blkno의 바이트 [validlo, validhi)를 가지며, 이는
 * 항상 하나의 범위이고 논리 크기를 넘어서지 않는다.  유효한 바이트 안의
 * [dirtylo, dirtyhi) 바이트는 디스크의 파일보다 새롭다.  두 버퍼가 같은
 * 블록을 가지는 일은 없다.
 */
typedef struct BufFileBuffer
{
	int64		blkno;			/* 버퍼의 블록, 없으면 -1 */
	int			validlo;		/* 유효한 바이트의 시작 */
	int			validhi;		/* 그 끝; 없으면 validlo와 같다 */
	int			dirtylo;		/* 내려쓸 바이트의 시작 */
	int			dirtyhi;		/* 그 끝; 깨끗하면 dirtylo와 같다 */
	uint64		lastuse;		/* 마지막 접근 때 BufFile의 usecount */
	int			holds;			/* 블록에 대한 점유 수 */
	int			next;			/* 해시 체인의 다음 버퍼, 또는 -1 */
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
	 * BufFileAppend()가 대상의 마지막 파일을 짧게 남기지 않는 한,
	 * 마지막 파일을 제외한 모든 파일은 아직 버퍼에 있는 것까지 세어
	 * 길이가 정확히 MAX_PHYSICAL_FILESIZE이다.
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
	 * 아직 쓰지 않은 버퍼를 포함한 논리 크기.  그 아래에서 디스크의 파일에
	 * 없는 바이트는 구멍이며, 0으로 읽힌다.  읽기 전용으로 연 파일은
	 * 무언가가 필요로 할 때까지 -1이며, 그 파일의 읽기는 디스크의 파일이
	 * 끝나는 곳에서 멈춘다.
	 */
	int64		size;

	/*
	 * 버퍼 풀.  버퍼는 처음 필요할 때, 그 수가 nheld + extrabufs보다 적은
	 * 동안 할당된다.
	 */
	BufFileBuffer *bufs;		/* nbufs개 항목 */
	int			nbufs;			/* 할당된 버퍼 수 */
	int			nheld;			/* 블록이 점유된 버퍼 수 */
	int			extrabufs;		/* 그 외에 허용되는 버퍼 수 */
	int			lastbuf;		/* 마지막으로 사용한 버퍼의 인덱스, 또는 -1;
								 * 항상 블록을 가지고 있다 */
	uint64		usecount;		/* LRU를 위한 버퍼 접근 수 */
	int		   *buckets;		/* 해시 체인의 헤드들, 또는 NULL */
	int64		bucketmask;		/* 버킷 수 - 1 */
};

static BufFile *makeBufFileCommon(int nfiles);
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
	file->extrabufs = temp_file_extra_buffers;
	file->lastbuf = -1;
	file->usecount = 0;
	file->buckets = NULL;
	file->bucketmask = 0;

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
 * BufFile을 닫는다
 *
 * 이것은 기반 File도 암묵적으로 FileClose한다.  fclose()와 달리, 임시
 * 파일은 닫을 때 삭제되므로 fileset의 파일에 대해서만 버퍼를 내려쓴다.
 */
void
BufFileClose(BufFile *file)
{
	int			i;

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

		buf->next = -1;
		if (buf->blkno >= 0)
		{
			int		   *head = &file->buckets[buf->blkno & file->bucketmask];

			buf->next = *head;
			*head = i;
		}
	}
}

/*
 * BufFileLimitBuffers
 *
 * 배치마다 파일을 하나 열고 각 파일을 차례로 훑고 지나가는 사용자처럼 더 많은
 * 버퍼로 얻는 것이 없는 사용자를 위해, 파일의 여분 버퍼 수를 'nbufs'로
 * 낮춘다(최소 하나).  현재 한도 이상인 값은 무시한다.  한도를 넘는 버퍼는
 * 내려쓰고 해제하며, 점유된 버퍼에서 멈춘다.
 */
void
BufFileLimitBuffers(BufFile *file, int nbufs)
{
	nbufs = Max(nbufs, 1);
	if (nbufs >= file->extrabufs)
		return;

	/* 플러시가 실패할 수 있으므로, 여분의 버퍼가 사라진 뒤에 한도를 낮춘다 */
	while (file->nbufs > file->nheld + nbufs)
	{
		int			i = file->nbufs - 1;
		BufFileBuffer *buf = &file->bufs[i];

		if (buf->holds > 0)
			break;
		BufFileFlushBuffer(file, buf);
		BufFileSetBlock(file, i, -1);
		pfree(buf->data);
		file->nbufs--;
		if (file->lastbuf == i)
			file->lastbuf = -1;
	}
	file->extrabufs = nbufs;
}

/*
 * BufFileTellBlock
 *
 * 현재 위치의 블록.
 */
int64
BufFileTellBlock(BufFile *file)
{
	return file->pos / BLCKSZ;
}

/*
 * BufFileHoldBlock
 *
 * BufFileUnholdBlock() 전까지 블록 'blkno'의 버퍼가 재사용되지 않게 한다; 풀은
 * 점유된 블록마다 버퍼 하나씩 늘어난다.  그 블록을 가진 버퍼가 없으면
 * 아무것도 점유하지 않고 false를 반환한다.  점유는 블록 단위로 세며, 그 블록을
 * 없애는 잘라내기만이 점유를 없앤다.
 */
bool
BufFileHoldBlock(BufFile *file, int64 blkno)
{
	int			i = BufFileFindBuffer(file, blkno);

	if (i < 0)
		return false;
	if (file->bufs[i].holds++ == 0)
		file->nheld++;
	return true;
}

/*
 * BufFileUnholdBlock
 *
 * BufFileHoldBlock()이 블록 'blkno'에 건 점유를 내려놓는다.
 */
void
BufFileUnholdBlock(BufFile *file, int64 blkno)
{
	int			i = BufFileFindBuffer(file, blkno);

	if (i >= 0 && file->bufs[i].holds > 0 && --file->bufs[i].holds == 0)
		file->nheld--;
}

/*
 * BufFileReadAt
 *
 * 구성 파일 'fileno'의 'offset'에서부터 'dest'로 최대 'size' 바이트를
 * 읽되, 그 파일의 끝에서 멈춘다.  읽은 바이트 수를 반환하며, 아직 존재하지
 * 않는 구성 파일이면 0이다.  BufFile의 위치와 버퍼는 건드리지 않는다.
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

	/* 짧은 읽기는 아무것도 반환하지 않는 읽기 전까지 파일의 끝이 아니다 */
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
 * 읽기가 멈추는 곳: 논리 크기, 그것을 모르는 동안에는 어디에서도 멈추지 않는다.
 */
static inline int64
BufFileReadLimit(BufFile *file)
{
	return file->size >= 0 ? file->size : PG_INT64_MAX;
}

/*
 * BufFileAddRange
 *
 * 범위 [*lo, *hi)를 [off, end)를 덮도록 넓힌다.  빈 범위는 어느 오프셋에나
 * 있을 수 있으므로, 넓히는 대신 교체한다.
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
		 i = file->bufs[i].next)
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
 * 없어지는데, 점유된 블록에 이런 일을 하는 것은 잘라내기뿐이다.
 */
static void
BufFileSetBlock(BufFile *file, int i, int64 blkno)
{
	BufFileBuffer *buf = &file->bufs[i];

	if (buf->blkno >= 0)
	{
		int		   *link = &file->buckets[buf->blkno & file->bucketmask];

		while (*link != i)
			link = &file->bufs[*link].next;
		*link = buf->next;
	}
	buf->blkno = blkno;
	if (buf->holds > 0)
		file->nheld--;
	buf->holds = 0;
	buf->next = -1;
	if (blkno >= 0)
	{
		int		   *head = &file->buckets[blkno & file->bucketmask];

		buf->next = *head;
		*head = i;
	}
}

/*
 * BufFileLoad
 *
 * 블록 'blkno'의 바이트 [lo, hi)를 버퍼의 같은 자리로 읽어 들이고, 'lo'부터
 * 유효한 바이트 수를 반환한다.  논리 크기를 아는 동안에는 전부이며, 구멍과
 * 크기 너머의 바이트는 0으로 읽힌다.  그렇지 않으면 디스크의 파일이 가진
 * 만큼이다.  파일에서 무엇이든 읽었다면 *didread를 설정하여, 호출자가 그
 * 블록을 한 번 계산에 넣게 한다.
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
 * 읽기를 위해, 버퍼의 블록에서 논리 크기 아래의 모든 바이트(또는 논리 크기를
 * 아직 모르는 동안에는 디스크의 파일이 가진 모든 바이트)를 읽어 들인다.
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
 * BufFileUseBuffer
 *
 * 버퍼 'i'에 대한 접근을 기록하고, 그 버퍼를 반환한다.
 */
static inline BufFileBuffer *
BufFileUseBuffer(BufFile *file, int i)
{
	BufFileBuffer *buf = &file->bufs[i];

	buf->lastuse = ++file->usecount;
	file->lastbuf = i;
	return buf;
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
	buf->lastuse = 0;
	buf->holds = 0;
	buf->next = -1;
	buf->data = data;
	return i;
}

/*
 * BufFileChooseVictim
 *
 * 꽉 찬 풀에서 재사용할 버퍼를 반환한다: 빈 버퍼, 그렇지 않으면 블록이
 * 점유되지 않은 버퍼 중 가장 오래전에 사용된 버퍼.  꽉 찬 풀에는 점유된
 * 블록의 버퍼 외에 적어도 하나의 버퍼가 더 있으므로, 그런 버퍼는 반드시 있다.
 */
static int
BufFileChooseVictim(BufFile *file)
{
	int			i = -1;

	for (int j = 0; j < file->nbufs; j++)
	{
		BufFileBuffer *buf = &file->bufs[j];

		if (buf->blkno < 0)
			return j;
		if (buf->holds == 0 &&
			(i < 0 || buf->lastuse < file->bufs[i].lastuse))
			i = j;
	}
	Assert(i >= 0);
	return i;
}

/*
 * BufFileGetBuffer
 *
 * 블록 'blkno'를 가진 버퍼를 반환하고, 가진 버퍼가 없으면 그 블록을 위해
 * 하나를 가져온다.  읽기의 경우, 반환 시 버퍼는 바이트 [off, end)를 파일이
 * 가진 만큼 가지고 있다.  쓰기의 경우 호출자가 버퍼를 채운다.  다른 블록에서
 * 가져온 버퍼는 더티이면 먼저 내려쓴다.
 */
static BufFileBuffer *
BufFileGetBuffer(BufFile *file, int64 blkno, int off, int end, bool write)
{
	int			i = BufFileFindBuffer(file, blkno);
	BufFileBuffer *buf;

	if (i < 0)
	{
		if (file->nbufs < file->nheld + file->extrabufs)
			i = BufFileAddBuffer(file);
		else
			i = BufFileChooseVictim(file);
		buf = &file->bufs[i];
		BufFileFlushBuffer(file, buf);

		/*
		 * 유효한 바이트가 없는 버퍼는 아래의 읽어 들이기가 실패해도 안전하다
		 */
		BufFileSetBlock(file, i, blkno);
		buf->validlo = buf->validhi = 0;
	}

	buf = BufFileUseBuffer(file, i);
	if (!write && (off < buf->validlo || end > buf->validhi))
		BufFileLoadForRead(file, buf);
	return buf;
}

/*
 * BufFileFillGap
 *
 * 버퍼의 유효한 바이트와 [off, end) 사이에서 버퍼에 없는 부분을 읽어 들인다.
 * 이는 유효한 바이트에 닿지 않는 그곳으로의 쓰기를 위한 것이며, 유효한
 * 바이트가 하나의 범위로 유지되게 한다.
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
 * 블록 경계인 'start'에서 'end'까지, 어떤 버퍼에도 없는 온전한 블록의 연속
 * 구간의 끝이다.  구성 파일의 끝에서 멈춘다.  호출자는 'start'의 블록을 이미
 * 확인했다.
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
 * 곧바로 'dest'로 읽으며, 파일의 논리적 끝에서 멈추고, 읽은 바이트 수를
 * 반환한다.  크기를 알고 있으면 그 수는 적어도 1이다.  구멍은 0으로 읽힌다.
 * 크기를 아직 모르는 동안에는 디스크의 파일이 끝나는 곳에서 읽기가 멈춘다.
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
 * 논리 크기이다.  읽기 전용으로 연 파일에서는 처음 필요할 때 디스크의 파일에서
 * 가져온다.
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
 * 버퍼의 더티 바이트를 내려쓴다.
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
			(void) BufFileUseBuffer(file, file->lastbuf);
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
 * BufFilePeekBackward
 *
 * 현재 위치보다 'skip' 바이트 앞에서 끝나는 정확히 'size' 바이트를 위치를
 * 옮기지 않고 읽는다.  'size'를 반환하거나, 위치가 파일의 시작이면 0을
 * 반환한다.  요청의 어느 부분이라도 파일 밖에 있으면 오류이다.
 *
 * 'skip'은 레코드를 거쳐 역방향으로 차례로 이동하는 호출자가 읽을 필요가 없는
 * 뒤쪽 바이트를 덮는다.  예를 들어 각 튜플 뒤의 tuplestore 길이 워드이다.
 * 요청은 그 끝에서부터 거꾸로 읽으므로, 마지막으로 사용된 버퍼는 다음 역방향
 * 읽기가 먼저 닿는 버퍼이다.
 */
size_t
BufFilePeekBackward(BufFile *file, void *ptr, size_t size, size_t skip)
{
	int64		reqend = file->pos - (int64) skip;
	int64		reqstart = reqend - (int64) size;
	int64		end = reqend;

	if (file->pos == 0)
		return 0;

	/* 요청이 모두 파일 안에 있지 않으면 요청의 어느 부분도 읽을 수 없다 */
	if (reqstart < 0 || reqend > BufFileKnownSize(file))
		ereport(ERROR,
				errcode_for_file_access(),
				file->name ?
				errmsg("could not read from file set \"%s\": read only %zu of %zu bytes",
					   file->name, (size_t) 0, size) :
				errmsg("could not read from temporary file: read only %zu of %zu bytes",
					   (size_t) 0, size));

	/* 마지막으로 사용된 버퍼가 요청 전체를 가지고 있는 경우가 많다 */
	if (file->lastbuf >= 0)
	{
		BufFileBuffer *buf = &file->bufs[file->lastbuf];
		int64		start = BufFileBlockStart(buf->blkno);

		if (reqstart >= start + buf->validlo && reqend <= start + buf->validhi)
		{
			memcpy(ptr, buf->data + (reqstart - start), size);
			(void) BufFileUseBuffer(file, file->lastbuf);
			return size;
		}
	}

	while (end > reqstart)
	{
		int64		blkno = (end - 1) / BLCKSZ;
		int64		start = BufFileBlockStart(blkno);
		int64		lo = Max(reqstart, start);

		if (lo == start && end == start + BLCKSZ &&
			BufFileFindBuffer(file, blkno) < 0)
		{
			/* 온전한 블록의 연속 구간을 구성 파일 안에서 뒤로 늘린다 */
			int64		segstart = BufFileLogicalPos(BufFilePosFile(start), 0);

			size_t		nread PG_USED_FOR_ASSERTS_ONLY;

			while (lo - BLCKSZ >= reqstart && lo > segstart &&
				   BufFileFindBuffer(file, lo / BLCKSZ - 1) < 0)
				lo -= BLCKSZ;
			nread = BufFileReadBlocks(file, lo, end,
									  (char *) ptr + (lo - reqstart));
			Assert(nread == (size_t) (end - lo));
		}
		else
		{
			BufFileBuffer *buf = BufFileGetBuffer(file, blkno,
												  (int) (lo - start),
												  (int) (end - start),
												  false);

			Assert(start + buf->validlo <= lo && end <= start + buf->validhi);
			memcpy((char *) ptr + (lo - reqstart), buf->data + (lo - start),
				   end - lo);
		}
		end = lo;
	}

	return size;
}

/*
 * 파일이 끝나는 세그먼트부터, 세그먼트를 시작하는 'end' 앞까지 모든
 * 세그먼트의 마지막 바이트를 써서, 각 세그먼트가 꽉 찬 길이를 가지게 한다.
 * 나머지는 0으로 읽히며 희소할 수 있지만, fd.c는 꽉 찬 길이를
 * temp_file_limit에 반영한다.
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
 * 'src'에서 온전한 블록 [start, start + n)을 쓴 뒤, 그중 어느 것이든 가진
 * 버퍼에 쓴 바이트를 주어 깨끗한 상태로 둔다.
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
	 * 유효한 바이트 안이나 바로 뒤에서 시작하므로 틈을 남기지 않는다.
	 */
	if (file->lastbuf >= 0 && size > 0)
	{
		BufFileBuffer *buf = &file->bufs[file->lastbuf];
		int64		off = file->pos - BufFileBlockStart(buf->blkno);

		if (off >= buf->validlo && off <= buf->validhi &&
			off + (int64) size <= BLCKSZ)
		{
			BufFileCopyToBuffer(buf, (int) off, ptr, (int) size);
			(void) BufFileUseBuffer(file, file->lastbuf);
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

	/* seek 성공! */
	file->pos = newPos;
	return 0;
}

/*
 * BufFileSeek
 *
 * BufFileSeekPos()와 같지만, 절대 위치를 세그먼트 번호와 그 안의 오프셋으로
 * 받는다.  상대 seek는 오프셋만 사용하고, 끝으로의 seek는 둘 다 무시한다.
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
 */
void
BufFileTell(BufFile *file, int *fileno, pgoff_t *offset)
{
	*fileno = BufFilePosFile(file->pos);
	*offset = BufFilePosOffset(file->pos);
}

/*
 * BufFileSeekBlock --- 블록 단위 seek
 *
 * 파일의 n번째 BLCKSZ 크기 블록의 시작으로 절대 seek를 수행한다.
 *
 * 결과는 정상이면 0, 아니면 EOF이다.  불가능한 seek를 시도하면 논리 위치는
 * 움직이지 않는다.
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
 * 원본 파일의 내용을 대상 파일의 끝에 덧붙인다.
 *
 * 이 동작은 "source"로부터 하부 자원의 소유권을 넘겨받는다는 점에
 * 유의하라.  호출자는 여기를 호출한 뒤에 source에 대해 BufFileClose를
 * 호출해서는 안 된다.  source와 target의 ResourceOwner도 일치해야 한다.
 *
 * 이 동작은 세그먼트 파일 목록을 조작하는 방식으로 이루어지므로, 파일
 * 내용은 항상 MAX_PHYSICAL_FILESIZE에 정렬된 경계에 덧붙여지며, 보통 경계
 * 앞에 빈 구멍을 만든다.  이 영역에는 의미 있는 데이터가 없으며 0으로
 * 읽힌다.  대상은 읽기 전용이 된다.
 *
 * 원본의 내용이 시작하는 대상 안의 블록 번호를 반환한다.  호출자는 원래
 * BufFile 공간 기준의 블록 위치로 작업할 때 이 값을 오프셋으로 적용해야
 * 한다.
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
 * BufFileTruncateFileSetPos
 *
 * BufFileCreateFileSet으로 만든 BufFile을 주어진 크기로 자른다.
 */
void
BufFileTruncateFileSetPos(BufFile *file, int64 size)
{
	int			fileno = BufFilePosFile(size);
	pgoff_t		offset = BufFilePosOffset(size);
	int			numFiles;
	char		segment_name[MAXPGPATH];
	int			i;

	Assert(size >= 0);

	/* 버퍼 중 어느 부분이 살아남는지 알아내는 것보다 간단하다 */
	BufFileFlush(file);
	numFiles = file->numFiles;

	/*
	 * Loop over all the files up to the given fileno and remove the files
	 * that are greater than the fileno and truncate the given file up to the
	 * offset. Note that we also remove the given fileno if the offset is 0
	 * provided it is not the first file in which we truncate it.
	 */
	for (i = file->numFiles - 1; i >= fileno; i--)
	{
		if ((i != fileno || offset == 0) && i != 0)
		{
			FileSetSegmentName(segment_name, file->name, i);
			FileClose(file->files[i]);
			if (!FileSetDelete(file->fileset, segment_name, true))
				ereport(ERROR,
						(errcode_for_file_access(),
						 errmsg("could not delete fileset \"%s\": %m",
								segment_name)));
			numFiles--;
		}
		else
		{
			if (FileTruncate(file->files[i], offset,
							 WAIT_EVENT_BUFFILE_TRUNCATE) < 0)
				ereport(ERROR,
						(errcode_for_file_access(),
						 errmsg("could not truncate file \"%s\": %m",
								FilePathName(file->files[i]))));
		}
	}

	file->numFiles = numFiles;
	file->size = BufFileDiskSize(file);

	/* 위의 플러시 후 모든 버퍼가 깨끗하므로, 그냥 버린다 */
	file->pos = Min(file->pos, size);
	for (i = 0; i < file->nbufs; i++)
	{
		BufFileSetBlock(file, i, -1);
		file->bufs[i].validlo = file->bufs[i].validhi = 0;
	}
	file->lastbuf = -1;
}

/*
 * BufFileTruncateTempPos
 *
 * BufFileCreateTemp()로 만든 파일을 주어진 크기로 잘라, 도중에 실패한 쓰기를
 * 되돌린다.  아무것도 쓰지 않으므로 쓰기 오류 뒤에도 동작한다.  'size'
 * 이전의 더티 데이터는 버퍼에 남는다.
 */
void
BufFileTruncateTempPos(BufFile *file, int64 size)
{
	int			fileno = BufFilePosFile(size);
	pgoff_t		offset = BufFilePosOffset(size);

	Assert(file->fileset == NULL && !file->readOnly);
	Assert(size >= 0 && size <= file->size);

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

	/* size 너머의 구성 파일을 닫으며, 이로써 그 파일들이 삭제된다 */
	while (file->numFiles - 1 > Max(fileno, 0))
		FileClose(file->files[--file->numFiles]);

	/* 마지막 것을 자른다 */
	if (fileno < file->numFiles)
	{
		pgoff_t		ondisk = FileSize(file->files[fileno]);

		if (ondisk < 0)
			ereport(ERROR,
					(errcode_for_file_access(),
					 errmsg("could not determine size of temporary file \"%s\": %m",
							FilePathName(file->files[fileno]))));
		if (ondisk > offset &&
			FileTruncate(file->files[fileno], offset,
						 WAIT_EVENT_BUFFILE_TRUNCATE) < 0)
			ereport(ERROR,
					(errcode_for_file_access(),
					 errmsg("could not truncate file \"%s\": %m",
							FilePathName(file->files[fileno]))));
	}

	file->size = size;
	file->pos = Min(file->pos, size);
}

/*
 * BufFileTruncateFileSetPos()와 같지만, 크기를 세그먼트 번호와 그 안의
 * 오프셋으로 받는다.
 */
void
BufFileTruncateFileSet(BufFile *file, int fileno, pgoff_t offset)
{
	Assert(fileno >= 0);
	BufFileTruncateFileSetPos(file, BufFileLogicalPos(fileno, offset));
}

/*
 * BufFileTruncateTempPos()와 같지만, 크기를 세그먼트 번호와 그 안의
 * 오프셋으로 받는다.
 */
void
BufFileTruncateTemp(BufFile *file, int fileno, pgoff_t offset)
{
	Assert(fileno >= 0);
	BufFileTruncateTempPos(file, BufFileLogicalPos(fileno, offset));
}
