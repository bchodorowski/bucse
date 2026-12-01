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

#include "unlink.h"

static int bucse_unlink(const char *path)
{
	logPrintf(LOG_DEBUG, "unlink %s\n", path);

	if (confIsReadOnly()) {
		logPrintf(LOG_ERROR, "bucse_unlink: cannot do that in readOnly mode\n");
		return -EROFS;
	}

	FilesystemFile *file = NULL;
	FilesystemDir *containingDir = NULL;

	int res = lookupFile(path, &containingDir, &file);
	if (res != 0) {
		return res;
	}
	if (file->flushing) {
		return RETRY_AFTER_FLUSH;
	}

	// flush file to be sure pending writes have been saved
	if (file->dirtyFlags != DirtyFlagNotDirty) {
		if (flushFile(file) != 0) {
			return -EIO;
		}
	}

	// construct new action, add it to actions
	Action* newAction = calloc(1, sizeof(Action));
	if (newAction == NULL) {
		logPrintf(LOG_ERROR, "bucse_unlink: malloc(): %s\n", strerror(errno));
		return -ENOMEM;
	}
	newAction->time = getNewActionTime();
	newAction->actionType = ActionTypeRemoveFile;

	newAction->path = getFullFilePath(file);
	if (newAction->path == NULL) {
		logPrintf(LOG_ERROR, "bucse_unlink: getFullFilePath() failed: %s\n", strerror(errno));
		free(newAction);
		return -ENOMEM;
	}
	newAction->content = NULL;
	newAction->contentLen = 0;
	newAction->size = 0;
	newAction->blockSize = 0;

	// write to json, encrypt call destination->addActionFile()
	if (encryptAndAddActionFile(newAction) != 0) {
		logPrintf(LOG_ERROR, "bucse_unlink: encryptAndAddActionFile failed\n");
		free(newAction->path);
		free(newAction);
		return -EIO;
	}

	// clear file's pending writes
	for (int i=0; i<file->pendingWrites.len; i++) {
		PendingWrite* pw = file->pendingWrites.objects[i];
		free(pw->buf);
		free(pw);
	}
	freeDynArray(&file->pendingWrites);
	file->pendingWritesSize = 0;

	// add to actions array
	addAction(newAction);

	// update filesystem
	if (removeFromDynArrayUnordered(&containingDir->files, (void*)file) != 0) {
		logPrintf(LOG_ERROR, "bucse_unlink: removeFromDynArrayUnordered() failed\n");
		return -EIO;
	}
	free(file);

	return 0;
}

int bucse_unlink_guarded(const char *path)
{
	pthread_mutex_lock(&bucseMutex);
	int result;
	while ((result = bucse_unlink(path)) == RETRY_AFTER_FLUSH) {
		waitForFlush();
	}
	pthread_mutex_unlock(&bucseMutex);
	return result;
}

