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

#include "operations.h"
#include "flush.h"

#include "release.h"

static int bucse_release(const char *path, struct fuse_file_info *fi)
{
	logPrintf(LOG_DEBUG, "release %s, access mode %d\n", path, fi->flags);

	if ((fi->flags & O_ACCMODE) == O_RDONLY) {
		return 0;
	}

	FilesystemDir *containingDir;
	const char *fileName;
	int res = lookupPath(path, &containingDir, &fileName);
	if (res != 0) {
		return res;
	}
	// nothing to do if the file was removed meanwhile
	FilesystemFile *file = findFile(containingDir, fileName);
	if (file == NULL) {
		return 0;
	}
	if (file->flushing) {
		return RETRY_AFTER_FLUSH;
	}
	if (fi->fh && file->writeHandles > 0) {
		file->writeHandles--;
	}
	// another handle that can write writes the rest when it is closed
	if (flushFileUnlocking(file, file->writeHandles > 0 ? FLUSH_DEFER_EXTENSION : 0) != 0) {
		return -EIO;
	}

	return 0;
}

int bucse_release_guarded(const char *path, struct fuse_file_info *fi)
{
	pthread_mutex_lock(&bucseMutex);
	int result;
	while ((result = bucse_release(path, fi)) == RETRY_AFTER_FLUSH) {
		waitForFlush();
	}
	pthread_mutex_unlock(&bucseMutex);
	return result;
}
