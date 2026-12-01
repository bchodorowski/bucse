#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fuse.h>
#include <pthread.h>

#include "../dynarray.h"
#include "../filesystem.h"
#include "../actions.h"
#include "../time.h"
#include "../log.h"

#include "operations.h"
#include "flush.h"

#include "read.h"

typedef struct {
	// a copy: file->content may change once bucseMutex is released
	char block[MAX_STORAGE_NAME_LEN];
	off_t offset;
	size_t len;
} BlockOffsetLen;

// use offset and size to determine which blocks contain the data that's needed
static int determineBlocksToRead(DynArray *blocksToRead, off_t offset, size_t size, FilesystemFile* file)
{
	if (offset > file->size) {
		return 0;
	}
	if (size > file->size - offset) {
		size = file->size - offset;
	}

	while (size > 0) {
		int blockIndex = offset / file->blockSize;
		off_t blockOffset = (offset % file->blockSize);
		size_t blockLen = file->blockSize - blockOffset;
		if (blockLen > size) {
			blockLen = size;
		}
		BlockOffsetLen *block = malloc(sizeof(BlockOffsetLen));
		if (!block) {
			logPrintf(LOG_ERROR, "determineBlocksToRead: malloc(): %s\n", strerror(errno));
			return 1;
		}
		memcpy(block->block, file->content + MAX_STORAGE_NAME_LEN * blockIndex,
			MAX_STORAGE_NAME_LEN);
		block->block[MAX_STORAGE_NAME_LEN - 1] = 0;
		block->offset = blockOffset;
		block->len = blockLen;
		if (addToDynArray(blocksToRead, block) != 0) {
			free(block);
			return 1;
		}

		offset += blockLen;
		size -= blockLen;
	}
	
	return 0;
}

static void freeBlocksToRead(DynArray *blocksToRead)
{
	for (int i=0; i<blocksToRead->len; i++) {
		free(blocksToRead->objects[i]);
	}
	freeDynArray(blocksToRead);
}

// finds the file at path; returns 0 or a negative errno
static int lookupFile(const char *path, FilesystemFile **file)
{
	if (path == NULL) {
		return -EIO;
	}
	if (strcmp(path, "/") == 0) {
		return -EACCES;
	}
	if (path[0] != '/') {
		return -ENOENT;
	}

	DynArray pathArray;
	memset(&pathArray, 0, sizeof(DynArray));
	const char *fileName = path_split(path+1, &pathArray);
	if (fileName == NULL) {
		logPrintf(LOG_ERROR, "bucse_read: path_split() failed\n");
		return -ENOMEM;
	}

	FilesystemDir *containingDir = findContainingDir(&pathArray);
	path_free(&pathArray);

	if (containingDir == NULL) {
		logPrintf(LOG_ERROR, "bucse_read: path not found when reading file %s\n", path);
		return -ENOENT;
	}

	*file = findFile(containingDir, fileName);
	if (*file == NULL) {
		return findDir(containingDir, fileName) ? -EACCES : -ENOENT;
	}
	return 0;
}

// with bucseMutex held: finds the blocks to read (and their block size)
static int prepareRead(const char *path, size_t size, off_t offset,
	DynArray *blocksToRead, int *blockSize)
{
	FilesystemFile *file = NULL;
	int res = lookupFile(path, &file);
	if (res != 0) {
		return res;
	}
	if (file->flushing) {
		return RETRY_AFTER_FLUSH;
	}

	if (file->dirtyFlags != DirtyFlagNotDirty) {
		if (flushFileUnlocking(file) != 0) {
			return -EIO;
		}
	}

	if (determineBlocksToRead(blocksToRead, offset, size, file) != 0) {
		logPrintf(LOG_ERROR, "bucse_read: determineBlocksToRead failed\n");
		return -ENOMEM;
	}
	*blockSize = file->blockSize;
	return 0;
}

// The blocks are fetched without bucseMutex, so that a slow read doesn't
// block other operations.
int bucse_read_guarded(const char *path, char *buf, size_t size, off_t offset,
		struct fuse_file_info *fi)
{
	(void) fi;

	logPrintf(LOG_DEBUG, "read %s, size: %zu, offset: %jd\n", path, size, (intmax_t)offset);

	DynArray blocksToRead;
	memset(&blocksToRead, 0, sizeof(DynArray));
	int blockSize = 0;

	pthread_mutex_lock(&bucseMutex);
	int res;
	while ((res = prepareRead(path, size, offset, &blocksToRead, &blockSize))
			== RETRY_AFTER_FLUSH) {
		waitForFlush();
	}
	pthread_mutex_unlock(&bucseMutex);
	if (res != 0) {
		freeBlocksToRead(&blocksToRead);
		return res;
	}

	// only the requested bytes are copied from the (cached) block: FUSE
	// reads in pieces of at most 128 KB, and a block can be up to 128 MB
	size_t copiedBytes = 0;
	int ioerror = 0;
	for (int i=0; i<blocksToRead.len; i++) {
		BlockOffsetLen* block = blocksToRead.objects[i];
		if (decryptBlock(block->block, blockSize,
			block->offset + block->len, block->offset,
			buf + copiedBytes) != 0) {
			ioerror = 1;
			break;
		}
		copiedBytes += block->len;
	}
	freeBlocksToRead(&blocksToRead);

	if (ioerror) {
		return -EIO;
	}

	// the file may have been removed or replaced meanwhile
	pthread_mutex_lock(&bucseMutex);
	FilesystemFile *file = NULL;
	if (lookupFile(path, &file) == 0) {
		file->atime = getCurrentTimeNs();
	}
	pthread_mutex_unlock(&bucseMutex);

	return copiedBytes;
}
