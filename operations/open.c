#include <stddef.h>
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
#include "../conf.h"

#include "operations.h"
#include "flush.h"

#include "open.h"

void noteOpenedHandle(FilesystemFile* file, struct fuse_file_info *fi)
{
	fi->fh = 0;
	if ((fi->flags & O_ACCMODE) != O_RDONLY) {
		fi->fh = 1;
		file->writeHandles++;
	}
}

// The caller must hold bucseMutex (bucse_create() calls it too).
int bucse_open(const char *path, struct fuse_file_info *fi)
{
	logPrintf(LOG_DEBUG, "open %s, access mode %d\n", path, fi->flags);

	// O_TRUNC truncates the file also with O_RDONLY
	if (confIsReadOnly() && (fi->flags & (O_WRONLY | O_RDWR | O_TRUNC))) {
		logPrintf(LOG_ERROR, "bucse_open: cannot do that in readOnly mode\n");
		return -EROFS;
	}

	FilesystemDir *containingDir;
	const char *fileName;
	int res = lookupPath(path, &containingDir, &fileName);
	if (res != 0) {
		return res;
	}

	FilesystemFile *file = findFile(containingDir, fileName);
	if (file) {
		if ((fi->flags & O_CREAT) && (fi->flags & O_EXCL)) {
			return -EEXIST;
		}
		if (fi->flags & O_TRUNC) {
			if (file->flushing) {
				return RETRY_AFTER_FLUSH;
			}
			file->truncSize = 0;
			file->dirtyFlags |= DirtyFlagPendingTrunc;
		}
		noteOpenedHandle(file, fi);
		return 0;
	}
	if (findDir(containingDir, fileName)) {
		return -EACCES;
	}
	if (!(fi->flags & O_CREAT)) {
		return -ENOENT;
	}
	if (confIsReadOnly()) {
		logPrintf(LOG_ERROR, "bucse_open: cannot do that in readOnly mode\n");
		return -EROFS;
	}
	res = addNewFile(containingDir, fileName);
	if (res != 0) {
		return res;
	}
	noteOpenedHandle(findFile(containingDir, fileName), fi);
	return 0;
}

int bucse_open_guarded(const char *path, struct fuse_file_info *fi)
{
	pthread_mutex_lock(&bucseMutex);
	int result;
	while ((result = bucse_open(path, fi)) == RETRY_AFTER_FLUSH) {
		waitForFlush();
	}
	pthread_mutex_unlock(&bucseMutex);
	return result;
}

