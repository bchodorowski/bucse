#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fuse.h>
#include <pthread.h>

#include "../dynarray.h"
#include "../filesystem.h"
#include "../actions.h"
#include "../log.h"
#include "../conf.h"

#include "operations.h"
#include "flush.h"

#include "truncate.h"

static int bucse_truncate(const char *path, long int newSize, struct fuse_file_info *fi)
{
	logPrintf(LOG_DEBUG, "truncate %s, size: %ld\n", path, newSize);

	if (confIsReadOnly()) {
		logPrintf(LOG_ERROR, "bucse_truncate: cannot do that in readOnly mode\n");
		return -EROFS;
	}

	if (newSize < 0) {
		return -EINVAL;
	}

	FilesystemFile *file = NULL;

	int res = lookupFile(path, NULL, &file);
	if (res != 0) {
		return res;
	}
	if (file->flushing) {
		return RETRY_AFTER_FLUSH;
	}

	// Local changes are flushed first, so file->size is the size the new
	// truncSize applies to; this also makes a shrink followed by an extend
	// zero the bytes in between (flushFile() keeps the old data only up to
	// the last truncSize). Not needed if they only create or extend the file
	// (e.g. its size set again before it is written): then the new truncSize
	// replaces the pending one.
	int onlyExtended = file->pendingWrites.len == 0
		&& !((file->dirtyFlags & DirtyFlagPendingTrunc) && file->truncSize < file->size);
	if (file->dirtyFlags != DirtyFlagNotDirty && !onlyExtended) {
		if (flushFile(file) != 0) {
			return -EIO;
		}
	}

	size_t currentSize = (file->dirtyFlags & DirtyFlagPendingTrunc) ? file->truncSize : file->size;
	if ((size_t)newSize == currentSize) {
		return 0;
	}

	// an extending truncate is pending too, without a buffer: flushFile()
	// writes the blocks past the old size as zeroes, one block at a time
	size_t oldTruncSize = file->truncSize;
	DirtyFlags oldDirtyFlags = file->dirtyFlags;
	file->truncSize = newSize;
	file->dirtyFlags |= DirtyFlagPendingTrunc;
	if ((size_t)newSize == file->size) {
		file->dirtyFlags &= ~DirtyFlagPendingTrunc;
	}

	// a truncate by path (truncate(2), no open handle) is flushed right away:
	// no release of a handle would flush it, so it would stay pending until
	// the file is flushed for another reason, or the unmount. If the flush
	// fails, the truncate is undone, so that it isn't applied later after
	// the error was returned.
	if (fi == NULL) {
		if (flushFile(file) != 0) {
			file->truncSize = oldTruncSize;
			file->dirtyFlags = oldDirtyFlags;
			return -EIO;
		}
	}

	return 0;
}

int bucse_truncate_guarded(const char *path, long int newSize, struct fuse_file_info *fi)
{
	pthread_mutex_lock(&bucseMutex);
	int result;
	while ((result = bucse_truncate(path, newSize, fi)) == RETRY_AFTER_FLUSH) {
		waitForFlush();
	}
	pthread_mutex_unlock(&bucseMutex);
	return result;
}

