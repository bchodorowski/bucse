#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/time.h>

#include "../actions.h"
#include "../dynarray.h"
#include "../filesystem.h"
#include "../time.h"
#include "../destinations/dest.h"
#include "../encryption/encr.h"
#include "../log.h"
#include "../cache.h"
#include "../conf.h"

#include "operations.h"

pthread_mutex_t bucseMutex;

int lookupPath(const char* path, FilesystemDir** containingDir, const char** name)
{
	if (path == NULL) {
		return -EIO;
	}
	if (path[0] != '/') {
		return -ENOENT;
	}
	if (path[1] == '\0') {
		return -EACCES;
	}

	DynArray pathArray;
	memset(&pathArray, 0, sizeof(DynArray));
	*name = path_split(path+1, &pathArray);
	if (*name == NULL) {
		logPrintf(LOG_ERROR, "lookupPath: path_split() failed\n");
		return -ENOMEM;
	}
	*containingDir = findContainingDir(&pathArray);
	path_free(&pathArray);
	return *containingDir ? 0 : -ENOENT;
}

int lookupFile(const char* path, FilesystemDir** containingDir, FilesystemFile** file)
{
	FilesystemDir* dir;
	const char* name;
	int res = lookupPath(path, &dir, &name);
	if (res != 0) {
		return res;
	}
	*file = findFile(dir, name);
	if (*file == NULL) {
		return findDir(dir, name) ? -EACCES : -ENOENT;
	}
	if (containingDir) {
		*containingDir = dir;
	}
	return 0;
}

extern Destination *destination;
extern Encryption *encryption;

int checkNewFileName(const char* name)
{
	static const char suffix[] = ":Zone.Identifier";
	size_t suffixLen = sizeof(suffix) - 1;
	size_t len = strlen(name);

	if (conf.noZoneIdentifier && len >= suffixLen
		&& strcmp(name + len - suffixLen, suffix) == 0) {
		logPrintf(LOG_DEBUG, "refusing a new file %s\n", name);
		return -EINVAL;
	}
	return 0;
}

int addNewFile(FilesystemDir* containingDir, const char* name)
{
	int res = checkNewFileName(name);
	if (res != 0) {
		return res;
	}

	FilesystemFile* newFile = calloc(1, sizeof(FilesystemFile));
	if (newFile == NULL) {
		logPrintf(LOG_ERROR, "addNewFile: calloc(): %s\n", strerror(errno));
		return -ENOMEM;
	}
	// freed when the flush replaces it with the name in its action
	newFile->name = strdup(name);
	if (newFile->name == NULL) {
		logPrintf(LOG_ERROR, "addNewFile: strdup(): %s\n", strerror(errno));
		free(newFile);
		return -ENOMEM;
	}
	newFile->atime = newFile->mtime = getCurrentTimeNs();
	newFile->dirtyFlags = DirtyFlagPendingCreate;
	newFile->parentDir = containingDir;

	if (addToDynArray(&containingDir->files, newFile) != 0) {
		free((char*)newFile->name);
		free(newFile);
		return -ENOMEM;
	}
	return 0;
}

static int writeActionFile(Action** newActions, size_t count, uint64_t blocksConnection);

int encryptAndAddActionFile(Action* newAction)
{
	return writeActionFile(&newAction, 1, 0);
}

int encryptAndAddActionFiles(Action** newActions, size_t count)
{
	return writeActionFile(newActions, count, 0);
}

int encryptAndAddBlocksActionFile(Action* newAction, uint64_t blocksConnection)
{
	return writeActionFile(&newAction, 1, blocksConnection);
}

static int writeActionFile(Action** newActions, size_t count, uint64_t blocksConnection)
{
	// once the file is written, the caller adds its actions with
	// addAction(), which then can't fail
	if (reserveActions((int)count) != 0) {
		logPrintf(LOG_ERROR, "encryptAndAddActionFile: reserveActions() failed\n");
		return -5;
	}

	char* jsonData = serializeActions(newActions, count);
	if (jsonData == NULL) {
		logPrintf(LOG_ERROR, "encryptAndAddActionFile: serializeActions() failed\n");
		return -1;
	}

	char newActionFileName[MAX_STORAGE_NAME_LEN];
	if (getRandomStorageFileName(newActionFileName) != 0) {
		logPrintf(LOG_ERROR, "encryptAndAddActionFile: getRandomStorageFileName failed\n");
		free(jsonData);
		return -2;
	}

	size_t encryptedBufLen = 2 * MAX_ACTION_LEN;
	char* encryptedBuf = malloc(encryptedBufLen);
	if (encryptedBuf == NULL) {
		logPrintf(LOG_ERROR, "encryptAndAddActionFile: malloc(): %s\n", strerror(errno));
		free(jsonData);
		return -3;
	}
	int result = encryption->encrypt(EncrAction, NULL, jsonData, strlen(jsonData),
		encryptedBuf, &encryptedBufLen);

	if (result != 0) {
		logPrintf(LOG_ERROR, "encryptAndAddActionFile: encrypt failed: %d\n", result);
		free(jsonData);
		free(encryptedBuf);
		return -4;
	}

	result = destination->addActionFile(newActionFileName, encryptedBuf, encryptedBufLen,
		blocksConnection);
	free(jsonData);
	free(encryptedBuf);
	return result;
}

int recreatePendingDirs(FilesystemDir* dir)
{
	if (dir == NULL) {
		return 0;
	}

	int result = recreatePendingDirs(dir->parentDir);
	if (result != 0 || !dir->pendingCreate) {
		return result;
	}

	Action* newAction = calloc(1, sizeof(Action));
	if (newAction == NULL) {
		logPrintf(LOG_ERROR, "recreatePendingDirs: malloc(): %s\n", strerror(errno));
		return -ENOMEM;
	}
	newAction->time = getNewActionTime();
	newAction->actionType = ActionTypeAddDirectory;
	newAction->path = getFullDirPath(dir);
	if (newAction->path == NULL) {
		logPrintf(LOG_ERROR, "recreatePendingDirs: getFullDirPath() failed\n");
		free(newAction);
		return -ENOMEM;
	}
	newAction->content = NULL;
	newAction->contentLen = 0;
	newAction->size = 0;
	newAction->blockSize = 0;

	if (encryptAndAddActionFile(newAction) != 0) {
		logPrintf(LOG_ERROR, "recreatePendingDirs: encryptAndAddActionFile failed\n");
		free(newAction->path);
		free(newAction);
		return -EIO;
	}

	logPrintf(LOG_WARNING, "directory %s was removed by another client, added it again\n",
		newAction->path);

	// dir->name still points to the path of the action that added the dir
	// first; actions are kept until bucse-mount exits
	addAction(newAction);
	dir->pendingCreate = 0;
	return 0;
}

// guards the cache and loadingBlocks
static pthread_mutex_t blockMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t blockLoaded = PTHREAD_COND_INITIALIZER;
// blocks being fetched, so that a block is fetched only once at a time
static DynArray loadingBlocks;

static int findLoadingBlock(const char* block)
{
	for (int i = 0; i < loadingBlocks.len; i++) {
		if (strcmp(loadingBlocks.objects[i], block) == 0) {
			return i;
		}
	}
	return -1;
}

// fetches a block from the destination and decrypts it; runs without locks
static int fetchBlock(const char* block, size_t maxBlockSize,
	char** data, size_t* dataSize)
{
	size_t encryptedBufSize = getMaxEncryptedBlockSize(maxBlockSize);
	char* encryptedBuf = malloc(encryptedBufSize);
	if (encryptedBuf == NULL) {
		logPrintf(LOG_ERROR, "decryptBlock: malloc(): %s\n", strerror(errno));
		return 6;
	}
	int res = destination->getStorageFile(block, encryptedBuf, &encryptedBufSize);
	if (res != 0) {
		logPrintf(LOG_ERROR, "decryptBlock: getStorageFile failed for %s: %d\n",
				block, res);
		free(encryptedBuf);
		return 1;
	}

	size_t decryptedBufSize = maxBlockSize + DECRYPTED_BUFFER_MARGIN;
	char* decryptedBuf = malloc(decryptedBufSize);
	if (decryptedBuf == NULL) {
		logPrintf(LOG_ERROR, "decryptBlock: malloc(): %s\n", strerror(errno));
		free(encryptedBuf);
		return 6;
	}
	res = encryption->decrypt(EncrBlock, block, encryptedBuf, encryptedBufSize,
			decryptedBuf, &decryptedBufSize);
	free(encryptedBuf);
	if (res != 0) {
		logPrintf(LOG_ERROR, "decryptBlock: decrypt failed: %d\n", res);
		free(decryptedBuf);
		return 2;
	}

	if (decryptedBufSize > maxBlockSize) {
		logPrintf(LOG_ERROR, "decryptBlock: decrypted block too large: %zu, at most %zu expected\n",
				decryptedBufSize, maxBlockSize);
		free(decryptedBuf);
		return 5;
	}

	// the cache takes the buffer: give back what the margin and
	// a shorter (last) block don't use
	char* shrunk = realloc(decryptedBuf, decryptedBufSize > 0 ? decryptedBufSize : 1);
	if (shrunk != NULL) {
		decryptedBuf = shrunk;
	}
	*data = decryptedBuf;
	*dataSize = decryptedBufSize;
	return 0;
}

static int copyBlock(const char* data, size_t size, size_t maxBlockSize,
	size_t expectedReadSize, size_t offset, char* dst)
{
	// checked on every call, not only when the block is fetched: a cached
	// block may be needed by a call that expects more of it, or allows less
	if (size > maxBlockSize) {
		logPrintf(LOG_ERROR, "decryptBlock: decrypted block too large: %zu, at most %zu expected\n",
				size, maxBlockSize);
		return 5;
	}
	if (size < expectedReadSize) {
		logPrintf(LOG_ERROR, "decryptBlock: expected decrypted block size at least %zu, got %zu\n",
				expectedReadSize, size);
		return 3;
	}
	memcpy(dst, data + offset, expectedReadSize - offset);
	return 0;
}

int decryptBlock(const char* block, size_t maxBlockSize, size_t expectedReadSize,
	size_t offset, char* dst)
{
	if (offset > expectedReadSize) {
		logPrintf(LOG_ERROR, "decryptBlock: offset %zu past expectedReadSize %zu\n",
				offset, expectedReadSize);
		return 8;
	}

	pthread_mutex_lock(&blockMutex);
	for (;;) {
		const char* cachedData;
		size_t cachedSize;
		if (cacheGet(block, &cachedData, &cachedSize) == 0) {
			int res = copyBlock(cachedData, cachedSize, maxBlockSize,
				expectedReadSize, offset, dst);
			pthread_mutex_unlock(&blockMutex);
			return res;
		}
		if (findLoadingBlock(block) < 0) {
			break;
		}
		pthread_cond_wait(&blockLoaded, &blockMutex);
	}
	// block stays valid until it's removed below, before returning
	if (addToDynArray(&loadingBlocks, (void*)block) != 0) {
		pthread_mutex_unlock(&blockMutex);
		return 6;
	}
	pthread_mutex_unlock(&blockMutex);

	char* data;
	size_t dataSize;
	int res = fetchBlock(block, maxBlockSize, &data, &dataSize);

	pthread_mutex_lock(&blockMutex);
	removeFromDynArrayUnorderedByIndex(&loadingBlocks, findLoadingBlock(block));
	if (loadingBlocks.len == 0) {
		freeDynArray(&loadingBlocks);
	}
	pthread_cond_broadcast(&blockLoaded);
	if (res == 0) {
		res = copyBlock(data, dataSize, maxBlockSize, expectedReadSize, offset, dst);
		if (cachePut(block, data, dataSize) != 0) {
			logPrintf(LOG_WARNING, "decryptBlock: cachePut failed\n");
			free(data);
		}
	}
	pthread_mutex_unlock(&blockMutex);
	return res;
}
