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
#include "open.h"
#include "flush.h"

#include "create.h"

static int bucse_create(const char *path, mode_t mode, struct fuse_file_info *fi)
{
	logPrintf(LOG_DEBUG, "create %s, mode %d, access mode %d\n", path, mode, fi->flags);

	if (confIsReadOnly()) {
		logPrintf(LOG_ERROR, "bucse_create: cannot do that in readOnly mode\n");
		return -EROFS;
	}

	FilesystemDir *containingDir = NULL;
	const char *fileName = NULL;

	int res = lookupPath(path, &containingDir, &fileName);
	if (res != 0) {
		return res;
	}
	FilesystemFile *file = findFile(containingDir, fileName);
	if (file) {
		if ((fi->flags & O_CREAT) && (fi->flags & O_EXCL)) {
			return -EEXIST;
		}
		// bucseMutex is already held
		return bucse_open(path, fi);
	}
	if (findDir(containingDir, fileName)) {
		return -EEXIST;
	}

	res = addNewFile(containingDir, fileName);
	if (res != 0) {
		return res;
	}
	noteOpenedHandle(findFile(containingDir, fileName), fi);
	return 0;
}

int bucse_create_guarded(const char *path, mode_t mode, struct fuse_file_info *fi)
{
	pthread_mutex_lock(&bucseMutex);
	int result;
	while ((result = bucse_create(path, mode, fi)) == RETRY_AFTER_FLUSH) {
		waitForFlush();
	}
	pthread_mutex_unlock(&bucseMutex);
	return result;
}

