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
 * (as managed by fd.c).  Currently, we only support the buffered-I/O
 * aspect of stdio: a read or write of the low-level File occurs only
 * when a buffer is filled or written out.  This is an even bigger win
 * for virtual Files than for ordinary kernel files, since reducing the
 * frequency with which a virtual File is touched reduces "thrashing"
 * of opening/closing file descriptors.  Whole blocks that a read or write
 * covers go straight between the file and the caller's memory.  A read
 * takes a block that is in a buffer from there instead, and a write copies
 * it into that buffer as well.  A write of one block in the buffer last
 * used goes into that buffer alone.  A file only ever read and written in
 * whole blocks at block boundaries therefore never allocates a buffer.
 *
 * Reads and writes share a pool of buffers, each for one block, and no two
 * buffers have the same block.  Written data stays in its buffer until the
 * buffer is reused or the file must be complete on disk.  A block held with
 * BufFileHoldBlock() keeps its buffer.  A block not in the pool gets a new
 * buffer while the pool has fewer buffers than held blocks plus the extra
 * buffers, temp_file_extra_buffers as it was when the file was made (see
 * also BufFileLimitBuffers()).  Otherwise it takes the least recently used
 * buffer whose block is not held.  The buffers are not counted in any
 * work_mem budget.
 *
 * temp_blks_read counts a block once per call that reads any of it from the
 * file, and temp_blks_written once per buffer written out or per whole block
 * written directly.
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

/* A buffer is one block long, so it never crosses a segment */
StaticAssertDecl(MAX_PHYSICAL_FILESIZE % BLCKSZ == 0,
				 "BufFile segment size must be a multiple of BLCKSZ");

/*
 * Positions are kept as byte offsets within the logical file, which runs
 * through the segments one after another.  They are never negative, and
 * neither is a segment number.
 */
#define BufFileLogicalPos(fileno, offset) \
	(((int64) (fileno) << BUFFILE_SEG_SHIFT) + (offset))
#define BufFilePosFile(lpos)	((int) ((lpos) >> BUFFILE_SEG_SHIFT))
#define BufFilePosOffset(lpos)	((pgoff_t) ((lpos) & (MAX_PHYSICAL_FILESIZE - 1)))
#define BufFileBlockStart(blkno)	((int64) (blkno) * BLCKSZ)

/* The farthest position, so that a segment number fits in an int */
#define BUFFILE_MAX_POS		BufFileLogicalPos(INT_MAX, 0)

/* GUC: extra buffers a BufFile may allocate beyond those of held blocks */
int			temp_file_extra_buffers = 1;

/*
 * One buffer of the pool.  It has the bytes [validlo, validhi) of block
 * blkno, always one range, which never extends past the logical size.  The
 * bytes [dirtylo, dirtyhi), within the valid ones, are newer than the file
 * on disk.  No two buffers have the same block.
 */
typedef struct BufFileBuffer
{
	int64		blkno;			/* block in the buffer, or -1 for none */
	int			validlo;		/* start of the valid bytes */
	int			validhi;		/* end of them; equal to validlo if none */
	int			dirtylo;		/* start of bytes to write out */
	int			dirtyhi;		/* end of them; equal to dirtylo if clean */
	uint64		lastuse;		/* BufFile's usecount at the last access */
	int			holds;			/* # of holds on the block */
	int			next;			/* next buffer in its hash chain, or -1 */
	char	   *data;			/* BLCKSZ bytes */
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
	 * All files except the last have length exactly MAX_PHYSICAL_FILESIZE,
	 * counting what is still in buffers, unless BufFileAppend() left a
	 * target's last one short.
	 */
	File	   *files;			/* palloc'd array with numFiles entries */

	bool		isInterXact;	/* keep open over transactions? */
	bool		readOnly;		/* has the file been set to read only? */

	FileSet    *fileset;		/* space for fileset based segment files */
	const char *name;			/* name of fileset based BufFile */

	/*
	 * resowner is the ResourceOwner to use for underlying temp files, and
	 * context is where the buffers are allocated when first needed.
	 */
	ResourceOwner resowner;
	MemoryContext context;

	int64		pos;			/* next read/write position in logical file */

	/*
	 * The logical size, including unwritten buffers.  Bytes below it that the
	 * file on disk lacks are holes, which read as zeros.  A file opened
	 * read-only has -1 until something needs it; its reads stop where the
	 * file on disk does.
	 */
	int64		size;

	/*
	 * The buffer pool.  Buffers are allocated when first needed, while there
	 * are fewer than nheld + extrabufs.
	 */
	BufFileBuffer *bufs;		/* nbufs entries */
	int			nbufs;			/* # of buffers allocated */
	int			nheld;			/* # of buffers whose block is held */
	int			extrabufs;		/* buffers allowed beyond those */
	int			lastbuf;		/* index of buffer last used, or -1; it always
								 * has a block */
	uint64		usecount;		/* # of buffer accesses, for LRU */
	int		   *buckets;		/* heads of hash chains, or NULL */
	int64		bucketmask;		/* # of buckets - 1 */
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
 * Close a BufFile
 *
 * This also implicitly FileCloses the underlying File.  Unlike fclose(), it
 * writes out its buffers only for a fileset's file, as a temporary file is
 * deleted on close.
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
 * Rebuild the hash chains with more buckets than the pool has buffers, a
 * power of two, so that a chain is short.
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
 * Lower the file's extra buffers to 'nbufs', at least one, for a user that
 * gains nothing from more, such as one that opens a file per batch and
 * passes through each in order.  A value at or above the current limit is
 * ignored.  Buffers past the limit are written out and freed, stopping at
 * one that is held.
 */
void
BufFileLimitBuffers(BufFile *file, int nbufs)
{
	nbufs = Max(nbufs, 1);
	if (nbufs >= file->extrabufs)
		return;

	/* Lower the limit once the extra buffers are gone, as a flush can fail */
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
 * The block of the current position.
 */
int64
BufFileTellBlock(BufFile *file)
{
	return file->pos / BLCKSZ;
}

/*
 * BufFileHoldBlock
 *
 * Keep the buffer of block 'blkno' from being reused until
 * BufFileUnholdBlock(); the pool grows by a buffer for each block held.
 * Returns false, holding nothing, if no buffer has the block.  Holds are
 * counted by block, and only a truncation that drops the block drops them.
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
 * Give up a hold that BufFileHoldBlock() took on block 'blkno'.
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
 * Read up to 'size' bytes into 'dest' from 'offset' of component file
 * 'fileno', stopping at its end.  Returns the number of bytes read, which is
 * zero for a component file that does not exist yet.  The BufFile's position
 * and buffers are not touched.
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

	/* A short read is not the end of the file until one returns nothing */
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
 * Where reads stop: the logical size, or nowhere while it is not known.
 */
static inline int64
BufFileReadLimit(BufFile *file)
{
	return file->size >= 0 ? file->size : PG_INT64_MAX;
}

/*
 * BufFileAddRange
 *
 * Widen the range [*lo, *hi) to cover [off, end).  An empty range may sit at
 * any offset, so it is replaced rather than widened.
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
 * Copy 'n' bytes into a buffer at 'off', which must touch or overlap its valid
 * bytes unless it has none, and add them to its dirty bytes.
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
 * Return the index of the buffer that has block 'blkno', or -1.
 */
static inline int
BufFileFindBuffer(BufFile *file, int64 blkno)
{
	if (file->lastbuf >= 0 && file->bufs[file->lastbuf].blkno == blkno)
		return file->lastbuf;
	if (file->buckets == NULL)
		return -1;				/* no buffer yet */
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
 * Give buffer 'i' block 'blkno', or no block if it is -1, keeping its hash
 * chain current.  Holds on the block it had are dropped, which only a
 * truncation does to a held block.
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
 * Read the bytes [lo, hi) of block 'blkno' into the same place in a buffer,
 * and return how many from 'lo' are valid.  While the logical size is known
 * that is all of them, with holes and bytes past the size read as zeros;
 * otherwise it is as many as the file on disk has.  Sets *didread if
 * anything was read from the file, so that the caller counts the block once.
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
 * Load every byte of a buffer's block below the logical size (or, while that
 * is not known, that the file on disk has), for a read.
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
		/* Only a write leaves the start of a block out, and it knows the size */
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
 * Note an access to buffer 'i', and return it.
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
 * Add a buffer with no block to the pool, and return its index.
 */
static int
BufFileAddBuffer(BufFile *file)
{
	BufFileBuffer *buf;
	char	   *data;
	int			i;

	/*
	 * Grow the arrays first and allocate the data last, so that a failure
	 * leaves the pool usable and nothing unreferenced.  Temporary files do
	 * not use direct I/O, so the data needs no alignment padding.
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
 * Return a buffer of the full pool to reuse: an empty one, else the least
 * recently used one whose block is not held.  One exists, as the full pool
 * has at least one buffer beyond those of held blocks.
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
 * Return the buffer that has block 'blkno', taking one for it if none has.
 * For a read it has the bytes [off, end) on return, as far as the file has
 * them; for a write the caller fills it.  A buffer taken from another block
 * is written out first if dirty.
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

		/* With no valid bytes the buffer is safe if the load below fails */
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
 * Load what a buffer lacks between its valid bytes and [off, end), for a
 * write there that does not touch them, so that the valid bytes stay one
 * range.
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
 * The end of the run of whole blocks from 'start', a block boundary, up to
 * 'end', that no buffer has, stopping at the end of the component file.
 * The caller has checked the block at 'start'.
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
 * Read the whole blocks [start, stop), which no buffer has and which lie in
 * one component file, straight into 'dest', stopping at the logical end of
 * the file, and return the number of bytes read, at least one if the size is
 * known.  Holes read as zeros; while the size is not known, the read stops
 * where the file on disk ends.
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
 * The logical size, taken from the file on disk the first time it is needed
 * for a file opened read-only.
 */
static int64
BufFileKnownSize(BufFile *file)
{
	if (file->size < 0)
		file->size = BufFileDiskSize(file);
	return file->size;
}

/*
 * Write 'nbytes' at logical offset 'start', which lie within one component
 * file.  That file is added here if this is its first data.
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
 * Write out a buffer's dirty bytes.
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

	/* The buffer last used often has the whole request */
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
		 * A block the request covers only in part is shared with what
		 * precedes or follows, which is likely read next, so it goes through
		 * a buffer.
		 */
		if (off == 0 && size >= BLCKSZ &&
			BufFileFindBuffer(file, blkno) < 0)
		{
			nthistime = BufFileReadBlocks(file, file->pos,
										  BufFileDirectRunEnd(file, file->pos,
															  file->pos + (int64) size),
										  ptr);
			if (nthistime == 0)
				break;			/* the end of a file of unknown size */
		}
		else
		{
			BufFileBuffer *buf;
			int			end = off + (int) Min(size, (size_t) (BLCKSZ - off));

			end = (int) Min(end, BufFileReadLimit(file) - BufFileBlockStart(blkno));
			buf = BufFileGetBuffer(file, blkno, off, end, false);
			end = Min(end, buf->validhi);
			if (end <= off)
				break;			/* the end of a file of unknown size */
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
 * Read exactly 'size' bytes that end 'skip' bytes before the current
 * position, without moving the position.  Returns 'size', or 0 if the
 * position is the start of the file.  It is an error for any of the request
 * to lie outside the file.
 *
 * 'skip' covers trailing bytes that a caller walking backward through records
 * need not read, such as tuplestore's length word after each tuple.  The
 * request is read from its end back, so the buffer last used is the one the
 * next backward read reaches first.
 */
size_t
BufFilePeekBackward(BufFile *file, void *ptr, size_t size, size_t skip)
{
	int64		reqend = file->pos - (int64) skip;
	int64		reqstart = reqend - (int64) size;
	int64		end = reqend;

	if (file->pos == 0)
		return 0;

	/* Nothing of the request can be read if it is not all in the file */
	if (reqstart < 0 || reqend > BufFileKnownSize(file))
		ereport(ERROR,
				errcode_for_file_access(),
				file->name ?
				errmsg("could not read from file set \"%s\": read only %zu of %zu bytes",
					   file->name, (size_t) 0, size) :
				errmsg("could not read from temporary file: read only %zu of %zu bytes",
					   (size_t) 0, size));

	/* The buffer last used often has the whole request */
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
			/* Extend the run of whole blocks back within the component file */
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
 * Write the last byte of every segment from the one the file ends in up to
 * 'end', which starts a segment, so that each has its full length.  The rest
 * reads as zeros and may be sparse, but fd.c charges the full length against
 * temp_file_limit.
 */
static void
BufFileFillSegments(BufFile *file, int64 end)
{
	char		zero = 0;

	Assert(BufFilePosOffset(end) == 0);

	for (int fileno = BufFilePosFile(file->size);
		 fileno < BufFilePosFile(end); fileno++)
	{
		/* Nothing has been written there, the buffers included */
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
 * After whole blocks [start, start + n) were written from 'src', give the
 * buffers that have any of them the bytes written, leaving them clean.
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
	 * Fast path: the write fits in the block of the buffer last used and
	 * starts within or right after its valid bytes, so it leaves no gap.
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
	 * Every segment before the one written must have its full length (see
	 * BufFileFillSegments).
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
			 * Write whole blocks straight to the file, up to the segment end.
			 * Buffers that have any of them must then match the file.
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
 * Like fseek(), with a byte offset into the logical file.  No data is read
 * or written.  Positions past the end are allowed up to BUFFILE_MAX_POS; a
 * read there gets nothing and a write leaves a hole.
 *
 * Result is 0 if OK, EOF if the position would be negative or past that
 * limit, in which case the logical position is not moved.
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
 * Like BufFileSeekPos(), with an absolute position given as a segment number
 * and an offset in it.  A relative seek uses only the offset, and a seek to
 * the end ignores both.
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
 * Like ftell(): the position in bytes from the start of the logical file.
 */
int64
BufFileTellPos(BufFile *file)
{
	return file->pos;
}

/*
 * BufFileTell
 *
 * Like BufFileTellPos(), as a segment number and an offset in it.  The offset
 * is always less than MAX_PHYSICAL_FILESIZE: the end of a full segment is
 * reported as the start of the next one, which may not exist yet.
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
 * Performs absolute seek to the start of the n'th BLCKSZ-sized block of
 * the file.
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
 * Returns the logical size of the given BufFile, in bytes, including data
 * still in buffers and any holes.  ereport()s on failure.
 */
int64
BufFileSize(BufFile *file)
{
	return BufFileKnownSize(file);
}

/*
 * Size of the file on disk, from the size of its last physical file.
 * ereport()s on failure.  Caller must have no dirty buffers; an appended
 * target has its size set by BufFileAppend().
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
 * boundary, typically creating empty holes before the boundary.  These
 * areas do not contain any interesting data, and read as zeros.  The target
 * becomes read-only.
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

	/* Buffered data's segment must exist before others follow it */
	BufFileFlush(target);
	(void) BufFileKnownSize(target);

	/* The segments that follow are the source's, which is read-only */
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
 * Truncate a BufFile created by BufFileCreateFileSet to the given size.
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

	/* Simpler than working out what part of the buffers survives */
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

	/* All buffers are clean after the flush above, so just drop them */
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
 * Truncate a file made by BufFileCreateTemp() to the given size, to undo a
 * write that failed part way.  Writes nothing, so it works after a write
 * error.  Dirty data before 'size' stays in the buffers.
 */
void
BufFileTruncateTempPos(BufFile *file, int64 size)
{
	int			fileno = BufFilePosFile(size);
	pgoff_t		offset = BufFilePosOffset(size);

	Assert(file->fileset == NULL && !file->readOnly);
	Assert(size >= 0 && size <= file->size);

	/* Drop what the buffers have past size */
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

	/* Close the component files past size, which deletes them */
	while (file->numFiles - 1 > Max(fileno, 0))
		FileClose(file->files[--file->numFiles]);

	/* Cut the last one */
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
 * Like BufFileTruncateFileSetPos(), with the size given as a segment number
 * and an offset in it.
 */
void
BufFileTruncateFileSet(BufFile *file, int fileno, pgoff_t offset)
{
	Assert(fileno >= 0);
	BufFileTruncateFileSetPos(file, BufFileLogicalPos(fileno, offset));
}

/*
 * Like BufFileTruncateTempPos(), with the size given as a segment number and
 * an offset in it.
 */
void
BufFileTruncateTemp(BufFile *file, int fileno, pgoff_t offset)
{
	Assert(fileno >= 0);
	BufFileTruncateTempPos(file, BufFileLogicalPos(fileno, offset));
}
