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
 * 쓰기는 버퍼가 채워지거나 비워질 때만 일어난다. 가상 File에 접근하는 빈도를
 * 줄이면 파일 디스크립터 열기/닫기의 "thrashing"이 줄어들므로, 이는 일반 커널
 * 파일보다 가상 File에서 훨씬 더 큰 이득이다. 예외는 버퍼를 다 쓴 뒤 남은 읽기
 * 부분이 한 블록 이상일 때의 그 부분과, 역방향 읽기가 버퍼에서 가져올 수 없는
 * 부분이며, 이들은 곧바로 호출자의 메모리로 들어간다.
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
#include "executor/instrument.h"
#include "miscadmin.h"
#include "pgstat.h"
#include "storage/buffile.h"
#include "storage/bufmgr.h"
#include "storage/fd.h"
#include "utils/resowner.h"
#include "utils/wait_event.h"

/*
 * We break BufFiles into gigabyte-sized segments, regardless of RELSEG_SIZE.
 * The reason is that we'd like large BufFiles to be spread across multiple
 * tablespaces when available.
 */
#define MAX_PHYSICAL_FILESIZE	0x40000000
#define BUFFILE_SEG_SIZE		(MAX_PHYSICAL_FILESIZE / BLCKSZ)

/*
 * This data structure represents a buffered file that consists of one or
 * more physical files (each accessed through a virtual file descriptor
 * managed by fd.c).
 */
struct BufFile
{
	int			numFiles;		/* number of physical files in set */
	/* all files except the last have length exactly MAX_PHYSICAL_FILESIZE */
	File	   *files;			/* palloc'd array with numFiles entries */

	bool		isInterXact;	/* keep open over transactions? */
	bool		dirty;			/* does buffer need to be written? */
	bool		readOnly;		/* has the file been set to read only? */

	FileSet    *fileset;		/* space for fileset based segment files */
	const char *name;			/* name of fileset based BufFile */

	/*
	 * resowner is the ResourceOwner to use for underlying temp files.  (We
	 * don't need to remember the memory context we're using explicitly,
	 * because after creation we only repalloc our arrays larger.)
	 */
	ResourceOwner resowner;

	/*
	 * "current pos" is position of start of buffer within the logical file.
	 * Position as seen by user of BufFile is (curFile, curOffset + pos).
	 */
	int			curFile;		/* file index (0..n) part of current pos */
	pgoff_t		curOffset;		/* offset part of current pos */
	int64		pos;			/* next read/write position in buffer */
	int64		nbytes;			/* total # of valid bytes in buffer */

	/*
	 * XXX Should ideally use PGIOAlignedBlock, but might need a way to avoid
	 * wasting per-file alignment padding when some users create many files.
	 */
	PGAlignedBlock buffer;
};

static BufFile *makeBufFileCommon(int nfiles);
static BufFile *makeBufFile(File firstfile);
static void extendBufFile(BufFile *file);
static void BufFileLoadBuffer(BufFile *file);
static void BufFileDumpBuffer(BufFile *file);
static void BufFileFlush(BufFile *file);
static File MakeNewFileSetSegment(BufFile *buffile, int segment);

/*
 * Create BufFile and perform the common initialization.
 */
static BufFile *
makeBufFileCommon(int nfiles)
{
	BufFile    *file = palloc_object(BufFile);

	file->numFiles = nfiles;
	file->isInterXact = false;
	file->dirty = false;
	file->resowner = CurrentResourceOwner;
	file->curFile = 0;
	file->curOffset = 0;
	file->pos = 0;
	file->nbytes = 0;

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
	pfree(file->files);
	pfree(file);
}

/*
 * BufFileReadAt
 *
 * 구성 파일 'fileno'의 'offset'에서부터 'dest'로 최대 'size' 바이트를
 * 읽되, 그 파일의 끝에서 멈춘다.  읽은 바이트 수를 반환한다.  BufFile의
 * 위치와 버퍼는 건드리지 않는다.
 */
static size_t
BufFileReadAt(BufFile *file, int fileno, pgoff_t offset, void *dest,
			  size_t size)
{
	File		thisfile = file->files[fileno];
	instr_time	io_start;
	instr_time	io_time;
	ssize_t		rc;

	if (track_io_timing)
		INSTR_TIME_SET_CURRENT(io_start);
	else
		INSTR_TIME_SET_ZERO(io_start);

	/*
	 * 'size'까지, 얻을 수 있는 만큼 읽는다.
	 */
	rc = FileRead(thisfile,
				  dest,
				  size,
				  offset,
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

	return rc;
}

/*
 * 버퍼를 거치지 않은 읽기는 [start, start + nbytes) 안에서 시작하는 블록의
 * 수로 계산한다.  그러면 연속된 직접 읽기는 요청이 블록을 어떻게 나누든
 * 각 블록을 한 번씩 계산에 넣는다; 이것이 버퍼 읽어 들이기 한 번당 하나와
 * 같아지는 것은 블록 정렬된 읽기에서뿐이다.
 */
static void
BufFileCountDirectRead(pgoff_t start, size_t nbytes)
{
	pgBufferUsage.temp_blks_read += (start + nbytes + BLCKSZ - 1) / BLCKSZ -
		(start + BLCKSZ - 1) / BLCKSZ;
}

/*
 * BufFileLoadBuffer
 *
 * 가능하면 curOffset부터 시작해 버퍼에 데이터를 읽어 들인다.
 * 호출 시 dirty = false, pos와 nbytes = 0이어야 한다.
 * 종료 시 nbytes는 읽어 들인 바이트 수이다.
 */
static void
BufFileLoadBuffer(BufFile *file)
{
	/* we choose not to advance curOffset here */
	file->nbytes = BufFileReadAt(file, file->curFile, file->curOffset,
								 file->buffer.data,
								 sizeof(file->buffer.data));

	if (file->nbytes > 0)
		pgBufferUsage.temp_blks_read++;
}

/*
 * BufFileDumpBuffer
 *
 * curOffset부터 시작해 버퍼 내용을 덤프한다.
 * 호출 시 dirty = true, nbytes > 0이어야 한다.
 * 종료 시 쓰기가 성공했으면 dirty가 지워지고 curOffset이 전진한다.
 * 실패한 쓰기는 버퍼와 그 위치를 그대로 남긴다.
 */
static void
BufFileDumpBuffer(BufFile *file)
{
	int64		wpos = 0;
	File		thisfile;
	int			curFile = file->curFile;
	pgoff_t		curOffset = file->curOffset;

	/*
	 * Unlike BufFileLoadBuffer, we must dump the whole buffer even if it
	 * crosses a component-file boundary; so we need a loop.
	 */
	while (wpos < file->nbytes)
	{
		int64		availbytes;
		instr_time	io_start;
		instr_time	io_time;
		size_t		bytestowrite;
		ssize_t		rc;

		/*
		 * Advance to next component file if necessary and possible.
		 */
		if (curOffset >= MAX_PHYSICAL_FILESIZE)
		{
			while (curFile + 1 >= file->numFiles)
				extendBufFile(file);
			curFile++;
			curOffset = 0;
		}

		/*
		 * Determine how much we need to write into this file.
		 */
		bytestowrite = file->nbytes - wpos;
		availbytes = MAX_PHYSICAL_FILESIZE - curOffset;

		if (bytestowrite > availbytes)
			bytestowrite = availbytes;

		thisfile = file->files[curFile];

		if (track_io_timing)
			INSTR_TIME_SET_CURRENT(io_start);
		else
			INSTR_TIME_SET_ZERO(io_start);

		rc = FileWrite(thisfile,
					   file->buffer.data + wpos,
					   bytestowrite,
					   curOffset,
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

		curOffset += rc;
		wpos += rc;

		pgBufferUsage.temp_blks_written++;
	}
	file->dirty = false;

	/*
	 * At this point, curOffset has been advanced to the end of the buffer,
	 * ie, its original value + nbytes.  We need to make it point to the
	 * logical file position, ie, original value + pos, in case that is less
	 * (as could happen due to a small backwards seek in a dirty buffer!)
	 */
	curOffset -= (file->nbytes - file->pos);
	if (curOffset < 0)			/* 세그먼트 경계를 넘을 수 있는 경우 처리 */
	{
		curFile--;
		Assert(curFile >= 0);
		curOffset += MAX_PHYSICAL_FILESIZE;
	}
	file->curFile = curFile;
	file->curOffset = curOffset;

	/*
	 * Now we can set the buffer empty without changing the logical position
	 */
	file->pos = 0;
	file->nbytes = 0;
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

	BufFileFlush(file);

	while (size > 0)
	{
		if (file->pos >= file->nbytes)
		{
			/* Try to load more data into buffer. */
			file->curOffset += file->pos;
			file->pos = 0;
			file->nbytes = 0;

			/*
			 * 필요하고 가능하면 다음 구성 파일로 넘어간다.
			 */
			if (file->curOffset >= MAX_PHYSICAL_FILESIZE &&
				file->curFile + 1 < file->numFiles)
			{
				file->curFile++;
				file->curOffset = 0;
			}

			/*
			 * 버퍼를 다 쓰고 나면, 블록 하나 이상인 나머지를 호출자의
			 * 메모리로 곧바로 읽는다.  여기에는 그 마지막 부분 블록도
			 * 포함되는데, 이 블록은 버퍼를 거쳐서도 한 번의 읽기가 들 것이기
			 * 때문이다.
			 */
			if (size >= BLCKSZ)
			{
				nthistime = BufFileReadAt(file, file->curFile,
										  file->curOffset, ptr, size);
				if (nthistime == 0)
					break;		/* 더 이상 읽을 데이터가 없다 */
				BufFileCountDirectRead(file->curOffset, nthistime);
				file->curOffset += nthistime;
				ptr = (char *) ptr + nthistime;
				size -= nthistime;
				nread += nthistime;
				continue;
			}

			BufFileLoadBuffer(file);
			if (file->nbytes <= 0)
				break;			/* no more data available */
		}

		nthistime = file->nbytes - file->pos;
		if (nthistime > size)
			nthistime = size;
		Assert(nthistime > 0);

		memcpy(ptr, file->buffer.data + file->pos, nthistime);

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
 * 현재 위치보다 'skip' 바이트 앞에서 끝나는 정확히 'size' 바이트를
 * 읽으며, 읽기가 실패하지 않는 한 위치를 옮기지 않는다.  'size'를
 * 반환하거나, 위치가 파일의 시작이면 0을 반환한다.  요청이 파일의 시작보다
 * 앞에서 시작하면 오류이다.
 *
 * 이것은 레코드를 역방향으로 차례로 이동하는 호출자를 위한 것이다.
 * 'skip'은 각 튜플 뒤의 tuplestore 길이 워드처럼, 호출자가 다음에 한 스텝
 * 뒤로 갈 때 다시 읽는 뒤쪽 바이트를 포함한다.  요청과 건너뛴 바이트가 한
 * 블록에 들어가지만 모두 버퍼에 있지는 않을 때, 버퍼는 정방향 읽기가 읽어
 * 들이는 그 위치에서 시작하는 블록이 아니라 그 위치에서 끝나는 블록으로
 * 다시 채워지므로, 블록보다 훨씬 작은 레코드는 블록당 한 번의 읽기가
 * 든다.
 *
 * 더 큰 요청은 버퍼가 담고 있는 만큼 버퍼에서 복사하고, 나머지는 버퍼를
 * 그대로 둔 채 호출자의 메모리로 곧바로 읽는다.
 */
size_t
BufFilePeekBackward(BufFile *file, void *ptr, size_t size, size_t skip)
{
	size_t		left = size;
	int			fileno;
	pgoff_t		end;

	BufFileFlush(file);

	if (file->curFile == 0 && file->curOffset + file->pos == 0)
		return 0;

	/* 위치에서 끝나는 블록으로 다시 채우고, 거기 있던 것은 버린다 */
	if (file->pos < skip + size && skip + size <= BLCKSZ)
	{
		int			nload;

		end = file->curOffset + file->pos;

		/* 구성 파일의 시작이면, 이전 구성 파일의 끝으로 간다 */
		if (end == 0)
		{
			Assert(file->curFile > 0);	/* 위치 0은 위에서 반환했다 */
			file->curFile--;
			end = MAX_PHYSICAL_FILESIZE;
		}
		nload = Min(end, BLCKSZ);
		file->curOffset = end - nload;
		file->pos = 0;
		file->nbytes = 0;
		BufFileLoadBuffer(file);
		if (file->nbytes < nload)
		{
			/*
			 * 그곳으로 seek한 뒤처럼 파일 끝을 넘은 곳이다.  버퍼는 비워 두고
			 * 아래에서 요청을 곧바로 읽는다.
			 */
			file->curOffset = end;
			file->nbytes = 0;
		}
		else
			file->pos = nload;
	}

	/* 요청이 그만큼 닿는다면, 버퍼는 요청의 끝부분을 담고 있다 */
	if (file->pos > skip)
	{
		size_t		inbuf = Min(left, (size_t) file->pos - skip);

		left -= inbuf;
		memcpy((char *) ptr + left,
			   file->buffer.data + file->pos - skip - inbuf, inbuf);
	}

	/*
	 * 나머지는 곧바로 호출자의 메모리로 읽는다.  요청이 건너뛴 바이트와 함께 한
	 * 블록에 들어가지 않을 때, 요청이 구성 파일의 시작을 넘어 닿을 때, 또는
	 * 끝을 넘어 seek한 뒤에는 나머지가 있다.  나머지는 복사된 부분이 시작하는
	 * 곳에서 끝나고, 아무것도 복사되지 않았다면 위치보다 'skip' 바이트 앞에서
	 * 끝난다.  여기서 'end'는 음수일 수 있다.
	 */
	fileno = file->curFile;
	end = file->curOffset + Min((pgoff_t) file->pos - (pgoff_t) skip, 0);
	while (left > 0)
	{
		size_t		nthistime;
		size_t		nread;

		/* 구성 파일의 시작이거나 그 앞이면, 이전 구성 파일로 간다 */
		if (end <= 0)
		{
			if (fileno == 0)
				break;
			fileno--;
			end += MAX_PHYSICAL_FILESIZE;
			continue;
		}
		nthistime = Min(left, (size_t) end);
		nread = BufFileReadAt(file, fileno, end - nthistime,
							  (char *) ptr + left - nthistime, nthistime);
		BufFileCountDirectRead(end - nthistime, nread);
		left -= nread;
		if (nread != nthistime)
			break;
		end -= nthistime;
	}

	if (left > 0)
		ereport(ERROR,
				errcode_for_file_access(),
				file->name ?
				errmsg("could not read from file set \"%s\": read only %zu of %zu bytes",
					   file->name, size - left, size) :
				errmsg("could not read from temporary file: read only %zu of %zu bytes",
					   size - left, size));

	return size;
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

	Assert(!file->readOnly);

	while (size > 0)
	{
		if (file->pos >= BLCKSZ)
		{
			/* Buffer full, dump it out */
			if (file->dirty)
				BufFileDumpBuffer(file);
			else
			{
				/* Hmm, went directly from reading to writing? */
				file->curOffset += file->pos;
				file->pos = 0;
				file->nbytes = 0;
			}
		}

		nthistime = BLCKSZ - file->pos;
		if (nthistime > size)
			nthistime = size;
		Assert(nthistime > 0);

		memcpy(file->buffer.data + file->pos, ptr, nthistime);

		file->dirty = true;
		file->pos += nthistime;
		if (file->nbytes < file->pos)
			file->nbytes = file->pos;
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
	if (file->dirty)
		BufFileDumpBuffer(file);

	Assert(!file->dirty);
}

/*
 * BufFileSeek
 *
 * Like fseek(), except that target position needs two values in order to
 * work when logical filesize exceeds maximum value representable by pgoff_t.
 * We do not support relative seeks across more than that, however.
 * I/O errors are reported by ereport().
 *
 * Result is 0 if OK, EOF if not.  Logical position is not moved if an
 * impossible seek is attempted.
 */
int
BufFileSeek(BufFile *file, int fileno, pgoff_t offset, int whence)
{
	int			newFile;
	pgoff_t		newOffset;

	switch (whence)
	{
		case SEEK_SET:
			if (fileno < 0)
				return EOF;
			newFile = fileno;
			newOffset = offset;
			break;
		case SEEK_CUR:

			/*
			 * Relative seek considers only the signed offset, ignoring
			 * fileno.
			 */
			newFile = file->curFile;
			newOffset = (file->curOffset + file->pos) + offset;
			break;
		case SEEK_END:

			/*
			 * The file size of the last file gives us the end offset of that
			 * file.
			 */
			newFile = file->numFiles - 1;
			newOffset = FileSize(file->files[file->numFiles - 1]);
			if (newOffset < 0)
				ereport(ERROR,
						(errcode_for_file_access(),
						 errmsg("could not determine size of temporary file \"%s\" from BufFile \"%s\": %m",
								FilePathName(file->files[file->numFiles - 1]),
								file->name)));
			break;
		default:
			elog(ERROR, "invalid whence: %d", whence);
			return EOF;
	}
	while (newOffset < 0)
	{
		if (--newFile < 0)
			return EOF;
		newOffset += MAX_PHYSICAL_FILESIZE;
	}
	if (newFile == file->curFile &&
		newOffset >= file->curOffset &&
		newOffset <= file->curOffset + file->nbytes)
	{
		/*
		 * Seek is to a point within existing buffer; we can just adjust
		 * pos-within-buffer, without flushing buffer.  Note this is OK
		 * whether reading or writing, but buffer remains dirty if we were
		 * writing.
		 */
		file->pos = (int64) (newOffset - file->curOffset);
		return 0;
	}
	/* Otherwise, must reposition buffer, so flush any dirty data */
	BufFileFlush(file);

	/*
	 * At this point and no sooner, check for seek past last segment. The
	 * above flush could have created a new segment, so checking sooner would
	 * not work (at least not with this code).
	 */

	/* convert seek to "start of next seg" to "end of last seg" */
	if (newFile == file->numFiles && newOffset == 0)
	{
		newFile--;
		newOffset = MAX_PHYSICAL_FILESIZE;
	}
	while (newOffset > MAX_PHYSICAL_FILESIZE)
	{
		if (++newFile >= file->numFiles)
			return EOF;
		newOffset -= MAX_PHYSICAL_FILESIZE;
	}
	if (newFile >= file->numFiles)
		return EOF;
	/* Seek is OK! */
	file->curFile = newFile;
	file->curOffset = newOffset;
	file->pos = 0;
	file->nbytes = 0;
	return 0;
}

void
BufFileTell(BufFile *file, int *fileno, pgoff_t *offset)
{
	*fileno = file->curFile;
	*offset = file->curOffset + file->pos;
}

/*
 * BufFileSeekBlock --- block-oriented seek
 *
 * Performs absolute seek to the start of the n'th BLCKSZ-sized block of
 * the file.  Note that users of this interface will fail if their files
 * exceed BLCKSZ * PG_INT64_MAX bytes, but that is quite a lot; we don't
 * work with tables bigger than that, either...
 *
 * Result is 0 if OK, EOF if not.  Logical position is not moved if an
 * impossible seek is attempted.
 */
int
BufFileSeekBlock(BufFile *file, int64 blknum)
{
	return BufFileSeek(file,
					   (int) (blknum / BUFFILE_SEG_SIZE),
					   (pgoff_t) (blknum % BUFFILE_SEG_SIZE) * BLCKSZ,
					   SEEK_SET);
}

/*
 * Returns the amount of data in the given BufFile, in bytes.
 *
 * Returned value includes the size of any holes left behind by BufFileAppend.
 * ereport()s on failure.
 */
int64
BufFileSize(BufFile *file)
{
	int64		lastFileSize;

	/* Get the size of the last physical file. */
	lastFileSize = FileSize(file->files[file->numFiles - 1]);
	if (lastFileSize < 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not determine size of temporary file \"%s\" from BufFile \"%s\": %m",
						FilePathName(file->files[file->numFiles - 1]),
						file->name)));

	return ((file->numFiles - 1) * (int64) MAX_PHYSICAL_FILESIZE) +
		lastFileSize;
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
 * areas do not contain any interesting data, and cannot be read from by
 * caller.
 *
 * Returns the block number within target where the contents of source
 * begins.  Caller should apply this as an offset when working off block
 * positions that are in terms of the original BufFile space.
 */
int64
BufFileAppend(BufFile *target, BufFile *source)
{
	int64		startBlock = (int64) target->numFiles * BUFFILE_SEG_SIZE;
	int			newNumFiles = target->numFiles + source->numFiles;
	int			i;

	Assert(source->readOnly);
	Assert(!source->dirty);

	if (target->resowner != source->resowner)
		elog(ERROR, "could not append BufFile with non-matching resource owner");

	target->files = repalloc_array(target->files, File, newNumFiles);
	for (i = target->numFiles; i < newNumFiles; i++)
		target->files[i] = source->files[i - target->numFiles];
	target->numFiles = newNumFiles;

	return startBlock;
}

/*
 * BufFileTruncateTemp
 *
 * BufFileCreateTemp()로 만든 파일을 주어진 fileno와 offset까지 뒤로
 * 잘라내며, 호출자는 이를 도중에 실패한 쓰기를 되돌리는 데 사용한다.
 * 아무것도 쓰지 않으므로 그 실패의 원인이 이를 막지 않는다; 그 지점
 * 이전의 더티 데이터는 버퍼에 남는다.  구멍 안에서 자르면 파일은 그
 * 길이를 유지한다.
 */
void
BufFileTruncateTemp(BufFile *file, int fileno, pgoff_t offset)
{
	int64		size = (int64) fileno * MAX_PHYSICAL_FILESIZE + offset;
	int64		bufstart = (int64) file->curFile * MAX_PHYSICAL_FILESIZE +
		file->curOffset;

	Assert(file->fileset == NULL && !file->readOnly);
	Assert(fileno >= 0 && offset >= 0);

	/*
	 * BufFileSeek()이 그렇듯이, 그 지점을 그 앞 바이트를 담고 있는 세그먼트로
	 * 나타낸다.  BufFileTell()은 세그먼트를 넘는 오프셋을 줄 수 있다.
	 */
	fileno = size > 0 ? (int) ((size - 1) / MAX_PHYSICAL_FILESIZE) : 0;
	offset = (pgoff_t) (size - (int64) fileno * MAX_PHYSICAL_FILESIZE);

	if (size > bufstart)
	{
		/* 버퍼가 그 지점 너머에 담고 있는 것을 버린다 */
		file->nbytes = Min(file->nbytes, size - bufstart);
		file->pos = Min(file->pos, file->nbytes);
		if (file->nbytes == 0)
			file->dirty = false;
	}
	else if (file->dirty && size > BufFileSize(file))
	{
		/*
		 * 버퍼는 자르기가 끝나는 구멍 너머에 있다.  구멍의 마지막 바이트를 쓸
		 * 데이터로 남겨, 파일이 여전히 그곳에서 끝나게 한다.
		 */
		file->curFile = fileno;
		file->curOffset = offset - 1;
		file->buffer.data[0] = 0;
		file->pos = file->nbytes = 1;
	}
	else
	{
		file->curFile = fileno;
		file->curOffset = offset;
		file->pos = file->nbytes = 0;
		file->dirty = false;
	}

	/* 그 지점 너머의 구성 파일을 닫으며, 이로써 그 파일들이 삭제된다 */
	while (file->numFiles - 1 > fileno)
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
}

/*
 * Truncate a BufFile created by BufFileCreateFileSet up to the given fileno
 * and the offset.
 */
void
BufFileTruncateFileSet(BufFile *file, int fileno, pgoff_t offset)
{
	int			numFiles;
	int			newFile = fileno;
	pgoff_t		newOffset;
	char		segment_name[MAXPGPATH];
	int			i;

	/* 버퍼가 파일들의 끝 너머 데이터를 담고 있을 수 있으므로 먼저 내려쓴다 */
	BufFileFlush(file);
	numFiles = file->numFiles;
	newOffset = file->curOffset;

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
			newOffset = MAX_PHYSICAL_FILESIZE;

			/*
			 * This is required to indicate that we have deleted the given
			 * fileno.
			 */
			if (i == fileno)
				newFile--;
		}
		else
		{
			if (FileTruncate(file->files[i], offset,
							 WAIT_EVENT_BUFFILE_TRUNCATE) < 0)
				ereport(ERROR,
						(errcode_for_file_access(),
						 errmsg("could not truncate file \"%s\": %m",
								FilePathName(file->files[i]))));
			newOffset = offset;
		}
	}

	file->numFiles = numFiles;

	/*
	 * If the truncate point is within existing buffer then we can just adjust
	 * pos within buffer.
	 */
	if (newFile == file->curFile &&
		newOffset >= file->curOffset &&
		newOffset <= file->curOffset + file->nbytes)
	{
		/* No need to reset the current pos if the new pos is greater. */
		if (newOffset <= file->curOffset + file->pos)
			file->pos = (int64) newOffset - file->curOffset;

		/* Adjust the nbytes for the current buffer. */
		file->nbytes = (int64) newOffset - file->curOffset;
	}
	else if (newFile == file->curFile &&
			 newOffset < file->curOffset)
	{
		/*
		 * The truncate point is within the existing file but prior to the
		 * current position, so we can forget the current buffer and reset the
		 * current position.
		 */
		file->curOffset = newOffset;
		file->pos = 0;
		file->nbytes = 0;
	}
	else if (newFile < file->curFile)
	{
		/*
		 * The truncate point is prior to the current file, so need to reset
		 * the current position accordingly.
		 */
		file->curFile = newFile;
		file->curOffset = newOffset;
		file->pos = 0;
		file->nbytes = 0;
	}
	/* Nothing to do, if the truncate point is beyond current file. */
}
