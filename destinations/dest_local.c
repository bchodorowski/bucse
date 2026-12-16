/*
 * destinations/dest_local.c
 *
 * An implementation of the local destination -- repository files are stored as
 * files in the filesystem.
 */

// for syncfs()
#define _GNU_SOURCE

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <inttypes.h>
#include <string.h>
#include <sys/types.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/inotify.h>
#include <pthread.h>

#include <json.h>

#include "../conf.h"
#include "../log.h"

#include "dest.h"
#include "actionFiles.h"

static char* repositoryPath;
static char* repositoryJsonFilePath;
static char* repositoryFilePath;
static char* repositoryActionsPath;
static char* repositoryStoragePath;

// how this destination finds new action files, defined below
static ActionFileSource localSource;

// set when a storage file was written but storage/ hasn't been synced since;
// guarded by syncMutex, which syncStorage() holds while it syncs, since
// flushes write blocks in parallel
static int storageUnsynced;
static pthread_mutex_t syncMutex = PTHREAD_MUTEX_INITIALIZER;

// fsync()s a file or a directory, so that its contents (for a directory: its
// entries) are on disk
static int syncPath(const char* path)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		logPrintf(LOG_ERROR, "syncPath: open(): %s\n", strerror(errno));
		return 1;
	}
	if (fsync(fd) != 0) {
		logPrintf(LOG_ERROR, "syncPath: fsync(): %s\n", strerror(errno));
		close(fd);
		return 2;
	}
	if (close(fd) != 0) {
		logPrintf(LOG_ERROR, "syncPath: close(): %s\n", strerror(errno));
		return 3;
	}
	return 0;
}

// Makes every storage file written so far durable, with one syncfs() instead
// of an fsync() per file. It syncs the whole filesystem that holds storage/
// (also data that isn't bucse's), but that's usually cheaper than an fsync()
// of each of the several blocks a flush writes.
static int syncStorageLocked()
{
	if (!storageUnsynced) {
		return 0;
	}

	int fd = open(repositoryStoragePath, O_RDONLY);
	if (fd < 0) {
		logPrintf(LOG_ERROR, "syncStorage: open(): %s\n", strerror(errno));
		return 1;
	}
	if (syncfs(fd) != 0) {
		logPrintf(LOG_ERROR, "syncStorage: syncfs(): %s\n", strerror(errno));
		close(fd);
		return 2;
	}
	close(fd);

	storageUnsynced = 0;
	return 0;
}

static int syncStorage()
{
	pthread_mutex_lock(&syncMutex);
	int res = syncStorageLocked();
	pthread_mutex_unlock(&syncMutex);
	return res;
}

// Writes buf to a new file at path. With doSync, the file is fsync()ed before
// it's closed.
static int writeWholeFile(const char* path, char *buf, size_t size, int doSync)
{
	FILE* file = fopen(path, "wb");
	if (file == NULL) {
		logPrintf(LOG_ERROR, "writeWholeFile: fopen(): %s\n", strerror(errno));
		return 1;
	}

	size_t bytesWritten = 0;
	while (!ferror(file) && bytesWritten < size) {
		bytesWritten += fwrite(buf + bytesWritten, 1, size - bytesWritten, file);
	}
	if (ferror(file)) {
		logPrintf(LOG_ERROR, "writeWholeFile: ferror() returned a non-zero value\n");
		fclose(file);
		return 2;
	}
	if (doSync) {
		if (fflush(file) != 0) {
			logPrintf(LOG_ERROR, "writeWholeFile: fflush(): %s\n", strerror(errno));
			fclose(file);
			return 3;
		}
		if (fsync(fileno(file)) != 0) {
			logPrintf(LOG_ERROR, "writeWholeFile: fsync(): %s\n", strerror(errno));
			fclose(file);
			return 4;
		}
	}
	if (fclose(file) != 0) {
		logPrintf(LOG_ERROR, "writeWholeFile: fclose(): %s\n", strerror(errno));
		return 5;
	}

	return 0;
}

int destLocalInit(char* repository)
{
	// construct file path of repository.json file
	repositoryJsonFilePath = malloc(MAX_FILEPATH_LEN);
	if (repositoryJsonFilePath == NULL) {
		logPrintf(LOG_ERROR, "destLocalInit: malloc(): %s\n", strerror(errno));

		return 1;
	}
	repositoryFilePath = malloc(MAX_FILEPATH_LEN);
	if (repositoryFilePath == NULL) {
		logPrintf(LOG_ERROR, "destLocalInit: malloc(): %s\n", strerror(errno));
		free(repositoryJsonFilePath);

		return 2;
	}
	repositoryActionsPath = malloc(MAX_FILEPATH_LEN);
	if (repositoryActionsPath == NULL) {
		logPrintf(LOG_ERROR, "destLocalInit: malloc(): %s\n", strerror(errno));

		free(repositoryJsonFilePath);
		free(repositoryFilePath);
		return 3;
	}
	repositoryStoragePath = malloc(MAX_FILEPATH_LEN);
	if (repositoryStoragePath == NULL) {
		logPrintf(LOG_ERROR, "destLocalInit: malloc(): %s\n", strerror(errno));

		free(repositoryJsonFilePath);
		free(repositoryFilePath);
		free(repositoryActionsPath);
		return 4;
	}

	repositoryPath = strdup(repository);
	if (repositoryPath == NULL) {
		free(repositoryJsonFilePath);
		free(repositoryFilePath);
		free(repositoryActionsPath);
		free(repositoryStoragePath);
		return 5;
	}

	snprintf(repositoryJsonFilePath, MAX_FILEPATH_LEN, "%s/repository.json", repository);
	snprintf(repositoryFilePath, MAX_FILEPATH_LEN, "%s/repository", repository);
	snprintf(repositoryActionsPath, MAX_FILEPATH_LEN, "%s/actions", repository);
	snprintf(repositoryStoragePath, MAX_FILEPATH_LEN, "%s/storage", repository);

	return 0;
}

void destLocalShutdown()
{
	if (repositoryJsonFilePath != NULL) {
		free(repositoryJsonFilePath);
		repositoryJsonFilePath = NULL;
	}
	if (repositoryFilePath != NULL) {
		free(repositoryFilePath);
		repositoryFilePath = NULL;
	}
	if (repositoryActionsPath != NULL) {
		free(repositoryActionsPath);
		repositoryActionsPath = NULL;
	}
	if (repositoryStoragePath != NULL) {
		free(repositoryStoragePath);
		repositoryStoragePath = NULL;
	}
	if (repositoryPath != NULL) {
		free(repositoryPath);
		repositoryPath = NULL;
	}

	actionFilesShutdown(&localSource);
}

int destLocalCreateDirs()
{
	struct stat s;
	int err;

	if (mkdir(repositoryPath, S_IRUSR | S_IWUSR | S_IXUSR
		| S_IRGRP | S_IXGRP
		| S_IROTH | S_IXOTH) != 0) {
		logPrintf(LOG_ERROR, "destLocalCreateDirs: mkdir(): %s\n", strerror(errno));
		return 1;
	}

	if (mkdir(repositoryActionsPath, S_IRUSR | S_IWUSR | S_IXUSR
		| S_IRGRP | S_IXGRP
		| S_IROTH | S_IXOTH) != 0) {
		logPrintf(LOG_ERROR, "destLocalCreateDirs: mkdir(): %s\n", strerror(errno));
		return 2;
	}

	if (mkdir(repositoryStoragePath, S_IRUSR | S_IWUSR | S_IXUSR
		| S_IRGRP | S_IXGRP
		| S_IROTH | S_IXOTH) != 0) {
		logPrintf(LOG_ERROR, "destLocalCreateDirs: mkdir(): %s\n", strerror(errno));
		return 3;
	}

	// check if repository json file already exists
	errno = 0;
	err = stat(repositoryJsonFilePath, &s);
	if (err != 0 && errno != ENOENT) {
		logPrintf(LOG_ERROR, "destLocalCreateDirs: stat(): %s\n", strerror(errno));
		return 4;
	} else if (err != 0 && errno == ENOENT) {
		// OK
	} else {
		logPrintf(LOG_ERROR, "destLocalCreateDirs: repository.json file already exists\n");
		return 5;
	}

	// check if repository file already exists
	errno = 0;
	err = stat(repositoryFilePath, &s);
	if (err != 0 && errno != ENOENT) {
		logPrintf(LOG_ERROR, "destLocalCreateDirs: stat(): %s\n", strerror(errno));
		return 6;
	} else if (err != 0 && errno == ENOENT) {
		// OK
	} else {
		logPrintf(LOG_ERROR, "destLocalCreateDirs: repository file already exists\n");
		return 7;
	}

	return 0;
}

int destLocalPutStorageFile(const char* filename, char *buf, size_t size)
{
	char* storageFilePath = malloc(MAX_FILEPATH_LEN);
	if (storageFilePath == NULL) {
		logPrintf(LOG_ERROR, "destLocalPutStorageFile: malloc(): %s\n", strerror(errno));

		return 1;
	}

	snprintf(storageFilePath, MAX_FILEPATH_LEN, "%s/%s", repositoryStoragePath, filename);

	int res = writeWholeFile(storageFilePath, buf, size, 0);
	free(storageFilePath);
	// not synced here: syncStorage() syncs all the blocks of a flush at once,
	// before the action that uses them is written. Set after the write, so
	// that a sync running meanwhile can't clear it.
	pthread_mutex_lock(&syncMutex);
	storageUnsynced = 1;
	pthread_mutex_unlock(&syncMutex);
	if (res != 0) {
		logPrintf(LOG_ERROR, "destLocalPutStorageFile: writeWholeFile() failed: %d\n", res);
		return 2;
	}

	return 0;
}

int destLocalGetStorageFile(const char* filename, char *buf, size_t *size)
{
	char* storageFilePath = malloc(MAX_FILEPATH_LEN);
	if (storageFilePath == NULL) {
		logPrintf(LOG_ERROR, "destLocalGetStorageFile: malloc(): %s\n", strerror(errno));

		return 1;
	}

	snprintf(storageFilePath, MAX_FILEPATH_LEN, "%s/%s", repositoryStoragePath, filename);

	FILE* file = fopen(storageFilePath, "r");
	free(storageFilePath);

	if (file == NULL) {
		logPrintf(LOG_ERROR, "destLocalGetStorageFile: fopen(): %s\n", strerror(errno));
		return 2;
	}

	size_t bytesRead = 0;
	while (!feof(file) && !ferror(file) && bytesRead < *size) {
		bytesRead += fread(buf + bytesRead, 1, *size - bytesRead, file);
	}
	if (ferror(file)) {
		logPrintf(LOG_ERROR, "destLocalGetStorageFile: ferror() returned a non-zero value\n");
		fclose(file);
		return 3;
	}
	fclose(file);

	if (bytesRead >= *size) {
		logPrintf(LOG_ERROR, "destLocalGetStorageFile: the file is too large for given buffer\n");

		return 4;
	}

	buf[bytesRead] = 0; // null termination
	*size = bytesRead;
	return 0;
}

// Removes an action file whose write failed if it holds less than all of it:
// no client accepts a part of one, and it would be read again forever.
static void removeIfIncomplete(const char* path, size_t size)
{
	struct stat s;
	if (stat(path, &s) != 0 || (uint64_t)s.st_size >= size) {
		return;
	}
	if (unlink(path) != 0) {
		logPrintf(LOG_ERROR, "removeIfIncomplete: unlink(): %s\n", strerror(errno));
		return;
	}
	logPrintf(LOG_WARNING, "the incompletely written action file %s was removed\n", path);
}

int destLocalAddActionFile(char* filename, char *buf, size_t size,
	uint64_t blocksConnection)
{
	// the blocks the action uses are on disk before the action file is
	// written, so that after a power loss a valid action never points to
	// missing blocks
	if (syncStorage() != 0) {
		logPrintf(LOG_ERROR, "destLocalAddActionFile: syncStorage() failed\n");
		return 1;
	}

	char* actionFilePath = malloc(MAX_FILEPATH_LEN);
	if (actionFilePath == NULL) {
		logPrintf(LOG_ERROR, "destLocalAddActionFile: malloc(): %s\n", strerror(errno));

		return 2;
	}

	snprintf(actionFilePath, MAX_FILEPATH_LEN, "%s/%s", repositoryActionsPath, filename);

	int res = writeWholeFile(actionFilePath, buf, size, 1);
	if (res != 0) {
		logPrintf(LOG_ERROR, "destLocalAddActionFile: writeWholeFile() failed: %d\n", res);
		removeIfIncomplete(actionFilePath, size);
		free(actionFilePath);
		return 3;
	}
	free(actionFilePath);
	// the action file's directory entry
	if (syncPath(repositoryActionsPath) != 0) {
		logPrintf(LOG_ERROR, "destLocalAddActionFile: syncPath() failed\n");
		return 4;
	}

	actionFilesMarkHandled(filename);
	return 0;
}

int destLocalCheckRepository()
{
	struct stat s;
	if (stat(repositoryJsonFilePath, &s) == 0) {
		return 0;
	}
	if (errno == ENOENT || errno == ENOTDIR) {
		return DEST_NO_REPOSITORY;
	}
	logPrintf(LOG_ERROR, "can't check %s: %s\n", repositoryJsonFilePath, strerror(errno));
	return 2;
}

int destLocalPutRepositoryJsonFile(char *buf, size_t size)
{
	int res = writeWholeFile(repositoryJsonFilePath, buf, size, 1);
	if (res != 0) {
		logPrintf(LOG_ERROR, "destLocalPutRepositoryJsonFile: writeWholeFile() failed: %d\n", res);
		return 1;
	}
	// the file's directory entry (and those of actions/ and storage/)
	if (syncPath(repositoryPath) != 0) {
		logPrintf(LOG_ERROR, "destLocalPutRepositoryJsonFile: syncPath() failed\n");
		return 2;
	}

	return 0;
}

int destLocalGetRepositoryJsonFile(char *buf, size_t *size)
{
	FILE* file = fopen(repositoryJsonFilePath, "r");
	if (file == NULL) {
		logPrintf(LOG_ERROR, "destLocalGetRepositoryJsonFile: fopen(): %s\n", strerror(errno));

		return 1;
	}

	size_t bytesRead = 0;
	while (!feof(file) && !ferror(file) && bytesRead < *size) {
		bytesRead += fread(buf + bytesRead, 1, *size - bytesRead, file);
	}
	if (ferror(file)) {
		logPrintf(LOG_ERROR, "destLocalGetRepositoryJsonFile: ferror() returned a non-zero value\n");
		fclose(file);
		return 2;
	}
	fclose(file);

	if (bytesRead >= *size) {
		logPrintf(LOG_ERROR, "destLocalGetRepositoryJsonFile: repository.json file is too large\n");

		return 3;
	}

	buf[bytesRead] = 0; // null termination
	*size = bytesRead;
	return 0;
}

int destLocalPutRepositoryFile(char *buf, size_t size)
{
	int res = writeWholeFile(repositoryFilePath, buf, size, 1);
	if (res != 0) {
		logPrintf(LOG_ERROR, "destLocalPutRepositoryFile: writeWholeFile() failed: %d\n", res);
		return 1;
	}
	// the file's directory entry (and those of actions/ and storage/)
	if (syncPath(repositoryPath) != 0) {
		logPrintf(LOG_ERROR, "destLocalPutRepositoryFile: syncPath() failed\n");
		return 2;
	}

	return 0;
}

int destLocalGetRepositoryFile(char *buf, size_t *size)
{
	FILE* file = fopen(repositoryFilePath, "r");
	if (file == NULL) {
		logPrintf(LOG_ERROR, "destLocalGetRepositoryFile: fopen(): %s\n", strerror(errno));

		return 1;
	}

	size_t bytesRead = 0;
	while (!feof(file) && !ferror(file) && bytesRead < *size) {
		bytesRead += fread(buf + bytesRead, 1, *size - bytesRead, file);
	}
	if (ferror(file)) {
		logPrintf(LOG_ERROR, "destLocalGetRepositoryFile: ferror() returned a non-zero value\n");
		fclose(file);
		return 2;
	}
	fclose(file);

	if (bytesRead >= *size) {
		logPrintf(LOG_ERROR, "destLocalGetRepositoryFile: repository file is too large\n");

		return 3;
	}

	buf[bytesRead] = 0; // null termination
	*size = bytesRead;
	return 0;
}

int destLocalIsTickable()
{
	return 1;
}

static int destLocalListActionFiles(ActionNames* names)
{
	DIR *actionsDir = opendir(repositoryActionsPath);
	if (actionsDir == NULL) {
		logPrintf(LOG_WARNING, "destLocalListActionFiles: opendir(): %s\n", strerror(errno));
		return 1;
	}

	for (;;) {
		errno = 0;
		struct dirent* actionDir = readdir(actionsDir);
		if (actionDir == NULL && errno == 0) {
			break;
		} else if (errno) {
			logPrintf(LOG_WARNING, "destLocalListActionFiles: readdir(): %s\n", strerror(errno));
			closedir(actionsDir);
			return 2;
		}
		if (actionDir->d_name[0] == '.') {
			continue;
		}
		if (addActionName(names, actionDir->d_name) != 0) {
			closedir(actionsDir);
			return 3;
		}
	}
	closedir(actionsDir);

	return 0;
}

static int destLocalReadActionFile(const char* name, char** buf, size_t* size)
{
	char* actionFilePath = malloc(MAX_FILEPATH_LEN);
	if (actionFilePath == NULL) {
		logPrintf(LOG_ERROR, "destLocalReadActionFile: malloc(): %s\n", strerror(errno));
		return 2;
	}
	snprintf(actionFilePath, MAX_FILEPATH_LEN, "%s/%s", repositoryActionsPath, name);

	FILE* file = fopen(actionFilePath, "r");
	free(actionFilePath);
	if (file == NULL) {
		if (errno == ENOENT) {
			return ACTION_FILE_MISSING;
		}
		logPrintf(LOG_ERROR, "destLocalReadActionFile: fopen(): %s\n", strerror(errno));
		return 3;
	}

	// get file size, handle errors if any
	int fseekRes = fseek(file, 0, SEEK_END);
	if (fseekRes < 0 ) {
		logPrintf(LOG_ERROR, "destLocalReadActionFile: fseek(): %s\n", strerror(errno));
		fclose(file);
		return 4;
	}
	long ftellRes = ftell(file);
	if (ftellRes < 0 ) {
		logPrintf(LOG_ERROR, "destLocalReadActionFile: ftell(): %s\n", strerror(errno));
		fclose(file);
		return 5;
	}
	fseekRes = fseek(file, 0, SEEK_SET);
	if (fseekRes < 0 ) {
		logPrintf(LOG_ERROR, "destLocalReadActionFile: fseek(): %s\n", strerror(errno));
		fclose(file);
		return 6;
	}
	size_t actionFileSize = (size_t)ftellRes;

	// at least 1 byte, so that an empty file doesn't look like a failure
	char* actionFileBuf = malloc(actionFileSize > 0 ? actionFileSize : 1);
	if (actionFileBuf == NULL) {
		logPrintf(LOG_ERROR, "destLocalReadActionFile: malloc(): %s\n", strerror(errno));
		fclose(file);
		return 7;
	}

	size_t bytesRead = 0;
	while (!feof(file) && !ferror(file) && bytesRead < actionFileSize) {
		bytesRead += fread(actionFileBuf + bytesRead, 1, actionFileSize - bytesRead, file);
	}
	if (ferror(file)) {
		logPrintf(LOG_ERROR, "destLocalReadActionFile: ferror() returned a non-zero value\n");
		free(actionFileBuf);
		fclose(file);
		return 8;
	}
	fclose(file);

	*buf = actionFileBuf;
	*size = bytesRead;
	return 0;
}

// inotify instance watching actions/, -1 when not watching
static int inotifyFd = -1;

static int destLocalStartWatch()
{
	inotifyFd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (inotifyFd < 0) {
		logPrintf(LOG_WARNING, "destLocalStartWatch: inotify_init1(): %s\n", strerror(errno));
		return 1;
	}
	// An action file is written under its final name, so it's complete
	// when it's closed after writing (IN_CLOSE_WRITE); a tar file of packed
	// actions is renamed when complete (IN_MOVED_TO). If actions/ itself
	// is removed or moved, the watch no longer sees the directory that is
	// listed (IN_DELETE_SELF, IN_MOVE_SELF).
	if (inotify_add_watch(inotifyFd, repositoryActionsPath, IN_CLOSE_WRITE | IN_MOVED_TO
		| IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR) < 0) {
		logPrintf(LOG_WARNING, "destLocalStartWatch: inotify_add_watch(): %s\n", strerror(errno));
		close(inotifyFd);
		inotifyFd = -1;
		return 2;
	}
	return 0;
}

static int destLocalPollWatch(ActionNames* names)
{
	// aligned for struct inotify_event, as in inotify(7)
	char buf[4096] __attribute__ ((aligned(__alignof__(struct inotify_event))));
	int result = WATCH_OK;

	for (;;) {
		ssize_t len = read(inotifyFd, buf, sizeof(buf));
		if (len < 0 && errno == EINTR) {
			continue;
		}
		if (len < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			break;
		}
		if (len <= 0) {
			logPrintf(LOG_WARNING, "destLocalPollWatch: read(): %s\n",
				len < 0 ? strerror(errno) : "end of file");
			return WATCH_FAILED;
		}

		const struct inotify_event* event;
		for (char* p = buf; p < buf + len; p += sizeof(struct inotify_event) + event->len) {
			event = (const struct inotify_event*)p;

			if (event->mask & IN_Q_OVERFLOW) {
				// events were dropped
				result = WATCH_LIST;
			} else if (event->mask & (IN_IGNORED | IN_UNMOUNT | IN_DELETE_SELF | IN_MOVE_SELF)) {
				logPrintf(LOG_WARNING, "destLocalPollWatch: %s was removed, moved or unmounted\n",
					repositoryActionsPath);
				return WATCH_FAILED;
			} else if (event->len > 0 && !(event->mask & IN_ISDIR) && event->name[0] != '.') {
				if (addActionName(names, event->name) != 0) {
					result = WATCH_LIST;
				}
			}
		}
	}

	return result;
}

static void destLocalStopWatch()
{
	if (inotifyFd >= 0) {
		close(inotifyFd);
		inotifyFd = -1;
	}
}

static ActionFileSource localSource = {
	.listActionFiles = destLocalListActionFiles,
	.readActionFile = destLocalReadActionFile,
	.startWatch = destLocalStartWatch,
	.pollWatch = destLocalPollWatch,
	.stopWatch = destLocalStopWatch,
};

int destLocalTick()
{
	return actionFilesTick(&localSource);
}

int destLocalStatfs(struct statvfs* stbuf)
{
	if (statvfs(repositoryPath, stbuf) != 0) {
		logPrintf(LOG_ERROR, "destLocalStatfs: statvfs(): %s\n", strerror(errno));
		return 1;
	}
	return 0;
}

int destLocalPostInit()
{
	return actionFilesPostInit(&localSource);
}

Destination destinationLocal = {
	.init = destLocalInit,
	.postInit = destLocalPostInit,
	.shutdown = destLocalShutdown,
	.createDirs = destLocalCreateDirs,
	.checkRepository = destLocalCheckRepository,
	.putStorageFile = destLocalPutStorageFile,
	.getStorageFile = destLocalGetStorageFile,
	.addActionFile = destLocalAddActionFile,
	.putRepositoryJsonFile = destLocalPutRepositoryJsonFile,
	.getRepositoryJsonFile = destLocalGetRepositoryJsonFile,
	.putRepositoryFile = destLocalPutRepositoryFile,
	.getRepositoryFile = destLocalGetRepositoryFile,
	.setCallbackActionAdded = actionFilesSetCallbackActionAdded,
	.setCallbackFlushActionsAdded = actionFilesSetCallbackFlushActionsAdded,
	.isTickable = destLocalIsTickable,
	.tick = destLocalTick,
	.statfs = destLocalStatfs,
};

