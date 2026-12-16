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

#include "../destinations/dest.h"
#include "../encryption/encr.h"

#include "operations.h"

#include "flush.h"

#define RESIZE_AT_BLOCKS_COUNT 32
// after a flush that kept every pending write
#define HOLD_ALL_RETRY_SIZE (1024 * 1024)

extern Destination *destination;
extern Encryption *encryption;

int flushesRunning;
static pthread_cond_t flushDone = PTHREAD_COND_INITIALIZER;

void waitForFlush()
{
	pthread_cond_wait(&flushDone, &bucseMutex);
}

int dirHasFlushingFile(FilesystemDir* dir)
{
	for (int i=0; i<dir->files.len; i++) {
		if (((FilesystemFile*)dir->files.objects[i])->flushing) {
			return 1;
		}
	}
	for (int i=0; i<dir->dirs.len; i++) {
		if (dirHasFlushingFile(dir->dirs.objects[i])) {
			return 1;
		}
	}
	return 0;
}

// determine block size using a file size
static int getBlockSize(size_t size)
{
	if (size == 0) {
		return 0;
	}

	// we want block size to be a power of 2,
	// in general, we aim to have between 4 and 8 blocks in a file,
	// unless we hit the MIN_BLOCK_SIZE or MAX_BLOCK_SIZE edge cases.
	// The size is a size_t and the block size never exceeds
	// MAX_BLOCK_SIZE, so nothing overflows for files of 4 GB and more.
	size /= 4;
	size_t result = MIN_BLOCK_SIZE;
	while (result < MAX_BLOCK_SIZE && result * 2 <= size) {
		result *= 2;
	}

	return (int)result;
}

static int determineBlocksToWrite(char *blocksToWrite, off_t offset, size_t size, int fileBlockSize)
{
	while (size > 0) {
		int blockIndex = offset / fileBlockSize;
		off_t blockOffset = (offset % fileBlockSize);
		size_t blockLen = fileBlockSize - blockOffset;
		if (blockLen > size) {
			blockLen = size;
		}

		blocksToWrite[blockIndex] = 1;

		offset += blockLen;
		size -= blockLen;
	}
	
	return 0;
}

// What a flush writes, worked out from the file and its local changes.
typedef struct {
	size_t newSize;
	// the old data that is kept: after a shrinking truncate, the bytes past
	// truncSize must read as zeroes if a write extends the file again
	size_t validSize;
	int newBlockSize;
	int newContentLen;
	// the block size changes, so every block is rewritten
	int resizeContent;
	// one byte per block: whether it is written (or else copied over); NULL
	// if no block is written
	char* blocksToWrite;
	// FLUSH_DEFER_EXTENSION: the pending extending truncate isn't applied
	int extensionDeferred;
	// ... and stays pending after the flush
	int keepTrunc;
	// FLUSH_COMPLETE_BLOCKS: the pending writes from this offset on stay
	// pending (SIZE_MAX: none)
	size_t heldFrom;
	// ... and so does everything else: nothing is written
	int holdAll;
} FlushPlan;

static void holdIncompleteBlocks(FilesystemFile* file, FlushPlan* plan);

static int planFlush(FilesystemFile* file, FlushPlan* plan, int mode)
{
	memset(plan, 0, sizeof(FlushPlan));
	plan->heldFrom = SIZE_MAX;

	plan->newSize = file->size;
	// truncSize is kept until the flush succeeds (the flag is cleared then),
	// so a failed flush can be retried with the same size
	if (file->dirtyFlags & DirtyFlagPendingTrunc) {
		if ((mode & FLUSH_DEFER_EXTENSION) && file->truncSize > file->size) {
			plan->extensionDeferred = 1;
		} else {
			plan->newSize = file->truncSize;
		}
	}
	plan->validSize = file->size < plan->newSize ? file->size : plan->newSize;
	for (int i=0; i<file->pendingWrites.len; i++) {
		PendingWrite* pw = file->pendingWrites.objects[i];
		if (plan->newSize < (pw->offset + pw->size)) {
			plan->newSize = (pw->offset + pw->size);
		}
	}
	size_t newSize = plan->newSize;
	plan->keepTrunc = plan->extensionDeferred && file->truncSize > newSize;
	// the size the file will have, if a deferred truncate tells it, so that
	// the block size fits it and doesn't have to change later
	size_t finalSize = plan->keepTrunc && newSize > 0 ? file->truncSize : newSize;

	// a file that has never been flushed with data has no block size yet
	plan->newBlockSize = file->blockSize;
	if (plan->newBlockSize == 0) {
		plan->newBlockSize = getBlockSize(finalSize);
	}
	int newBlockSize = plan->newBlockSize;
	if (newBlockSize > 0) {
		plan->newContentLen = newSize / newBlockSize + (int)(newSize % newBlockSize != 0);
	}

	// when the file shrinks and its new last block is partial, that block
	// is shorter than the stored one and has to be rewritten
	int lastBlockShrinks = newBlockSize > 0 && newSize < file->size
		&& newSize % newBlockSize != 0;

	// no block is written (an extending truncate needs new zeroed blocks)
	if (file->pendingWrites.len == 0 && !lastBlockShrinks && newSize <= file->size) {
		return 0;
	}

	// too many blocks: a bigger block size, and the whole file is rewritten
	if (plan->newContentLen > RESIZE_AT_BLOCKS_COUNT && newBlockSize < MAX_BLOCK_SIZE) {
		logPrintf(LOG_DEBUG, "flushFile: resize blocks\n");
		newBlockSize = plan->newBlockSize = getBlockSize(finalSize);
		plan->newContentLen = (int)(newSize / (size_t)newBlockSize)
			+ (int)(newSize % newBlockSize != 0);
		plan->resizeContent = 1;
	}

	char* blocksToWrite = malloc(plan->newContentLen);
	if (blocksToWrite == NULL) {
		logPrintf(LOG_ERROR, "flushFile: malloc(): %s\n", strerror(errno));
		return 1;
	}
	memset(blocksToWrite, plan->resizeContent, plan->newContentLen);
	for (int i=0; i<file->pendingWrites.len; i++) {
		PendingWrite* pw = file->pendingWrites.objects[i];
		determineBlocksToWrite(blocksToWrite, pw->offset, pw->size, newBlockSize);
	}
	// when there are writes past the kept data (validSize), blocks from
	// the one containing validSize up to the end may not have been
	// touched by them. They must be rewritten (not copied over), because
	// the bytes past validSize must be zeroes (e.g. a shrinking truncate
	// followed by a write past the new end)
	if (plan->validSize < newSize) {
		for (int i = (int)(plan->validSize / newBlockSize); i < plan->newContentLen; i++) {
			blocksToWrite[i] = 1;
		}
	}
	if (lastBlockShrinks) {
		blocksToWrite[plan->newContentLen - 1] = 1;
	}
	plan->blocksToWrite = blocksToWrite;
	if (mode & FLUSH_COMPLETE_BLOCKS) {
		holdIncompleteBlocks(file, plan);
	}

	int count = 0;
	for (int i=0; i<plan->newContentLen; i++) {
		count += blocksToWrite[i];
	}
	logPrintf(LOG_DEBUG, "flush file: %d blocks to write\n", count);
	return 0;
}

static int comparePendingWrites(const void* a, const void* b)
{
	off_t x = (*(PendingWrite* const*)a)->offset;
	off_t y = (*(PendingWrite* const*)b)->offset;
	return (x > y) - (x < y);
}

// FLUSH_COMPLETE_BLOCKS: the blocks from the first one whose data isn't
// complete (e.g. writes that arrive out of order) stay pending, so that each
// block is written once, when it's complete, and not again by the next flush.
static void holdIncompleteBlocks(FilesystemFile* file, FlushPlan* plan)
{
	// not with a resize (every block is rewritten) or a pending truncate
	// that is applied: the held blocks must be past the kept data or hold it
	if (plan->blocksToWrite == NULL || plan->resizeContent
		|| ((file->dirtyFlags & DirtyFlagPendingTrunc) && !plan->extensionDeferred)) {
		return;
	}
	int n = file->pendingWrites.len;
	PendingWrite** sorted = malloc((n > 0 ? n : 1) * sizeof(PendingWrite*));
	// the data that is there: the kept data, then the writes, merged
	size_t (*ranges)[2] = malloc((n + 1) * sizeof(*ranges));
	if (sorted == NULL || ranges == NULL) {
		// everything is written then
		free(sorted);
		free(ranges);
		return;
	}
	memcpy(sorted, file->pendingWrites.objects, n * sizeof(PendingWrite*));
	qsort(sorted, n, sizeof(PendingWrite*), comparePendingWrites);
	int rangeCount = 0;
	if (plan->validSize > 0) {
		ranges[0][0] = 0;
		ranges[0][1] = plan->validSize;
		rangeCount = 1;
	}
	for (int i=0; i<n; i++) {
		size_t start = sorted[i]->offset;
		size_t end = start + sorted[i]->size;
		if (rangeCount > 0 && start <= ranges[rangeCount - 1][1]) {
			if (end > ranges[rangeCount - 1][1]) {
				ranges[rangeCount - 1][1] = end;
			}
		} else if (end > start) {
			ranges[rangeCount][0] = start;
			ranges[rangeCount][1] = end;
			rangeCount++;
		}
	}
	free(sorted);

	// a block is complete when it has data up to its end, or up to the
	// file's final size if a deferred truncate tells it
	size_t finalSize = plan->extensionDeferred && plan->newSize <= file->truncSize
		? file->truncSize : SIZE_MAX;
	size_t blockSize = plan->newBlockSize;
	int first = -1;
	int r = 0;
	for (int i=0; i<plan->newContentLen && first < 0; i++) {
		if (!plan->blocksToWrite[i]) {
			continue;
		}
		size_t start = (size_t)i * blockSize;
		size_t end = start + blockSize < finalSize ? start + blockSize : finalSize;
		while (r < rangeCount && ranges[r][1] <= start) {
			r++;
		}
		if (r == rangeCount || ranges[r][0] > start || ranges[r][1] < end) {
			first = i;
		}
	}
	free(ranges);
	if (first < 0) {
		return;
	}

	size_t heldFrom = (size_t)first * blockSize;
	size_t heldSize = 0;
	int heldCount = 0;
	for (int i=0; i<n; i++) {
		PendingWrite* pw = file->pendingWrites.objects[i];
		size_t start = pw->offset;
		size_t end = start + pw->size;
		if (end > heldFrom) {
			heldCount++;
			heldSize += end - (start > heldFrom ? start : heldFrom);
		}
	}
	// too much would stay in memory (e.g. scattered writes): everything is
	// written, as without FLUSH_COMPLETE_BLOCKS
	if (heldSize > blockSize + MAX_PENDING_WRITES_SIZE / 2
		|| heldCount > MAX_PENDING_WRITES_COUNT / 2) {
		return;
	}

	int written = 0;
	for (int i=0; i<first; i++) {
		written += plan->blocksToWrite[i];
	}
	if (written == 0) {
		plan->holdAll = 1;
		return;
	}
	plan->heldFrom = heldFrom;
	// a held block inside the kept data is copied over as it is
	for (int i=first; i<plan->newContentLen; i++) {
		plan->blocksToWrite[i] = 0;
	}
	plan->newSize = heldFrom > plan->validSize ? heldFrom : plan->validSize;
	plan->newContentLen = (int)(plan->newSize / blockSize)
		+ (int)(plan->newSize % blockSize != 0);
	plan->keepTrunc = plan->extensionDeferred && file->truncSize > plan->newSize;
	logPrintf(LOG_DEBUG, "flush file: %d blocks to write, the rest is kept\n", written);
}

// Reads the old data of new block i into dst when the block size changes: the
// new block size is a multiple of the old one.
static int readResizedBlock(FilesystemFile* file, const FlushPlan* plan, int i, char* dst)
{
	size_t toRead = plan->newSize - ((size_t)i * plan->newBlockSize);
	if (toRead > (size_t)plan->newBlockSize) {
		toRead = plan->newBlockSize;
	}
	int sourceBlockIndex = (plan->newBlockSize / file->blockSize) * i;
	while (toRead > 0 && (size_t)sourceBlockIndex * file->blockSize < plan->validSize) {
		size_t expectedReadSize = file->size - ((size_t)sourceBlockIndex * file->blockSize);
		if (expectedReadSize > (size_t)file->blockSize) {
			expectedReadSize = file->blockSize;
		}
		if (expectedReadSize > toRead) {
			expectedReadSize = toRead;
		}
		// a longer block is fine: only expectedReadSize bytes of it are
		// copied, the rest of the new block is filled by the next one
		const char* block = file->content + (MAX_STORAGE_NAME_LEN * sourceBlockIndex);
		if (decryptBlock(block, file->blockSize, expectedReadSize, 0, dst) != 0) {
			return 1;
		}
		dst += expectedReadSize;
		toRead -= expectedReadSize;
		sourceBlockIndex++;
	}
	return 0;
}

// Builds new block i (the old data that is kept, zeroes past it, the pending
// writes on top) in decrypted, and stores it encrypted under a new name.
static int writeBlock(FilesystemFile* file, const FlushPlan* plan, int i,
	char* decrypted, char* encrypted, char* name)
{
	size_t blockSize = plan->newBlockSize;
	size_t decryptedBufSize = blockSize + DECRYPTED_BUFFER_MARGIN;
	memset(decrypted, 0, decryptedBufSize);

	if (plan->resizeContent) {
		if (readResizedBlock(file, plan, i, decrypted) != 0) {
			return 1;
		}
	} else if (i < file->contentLen && (size_t)i * blockSize < plan->validSize) {
		size_t expectedReadSize = file->size - ((size_t)i * file->blockSize);
		if (expectedReadSize > (size_t)file->blockSize) {
			expectedReadSize = file->blockSize;
		}
		// Versions before 2026-11 did not rewrite the last block when
		// truncating, so it may be longer than expected. Accept it, but
		// copy only up to the file's end: the rest must read as zeroes if
		// the file gets extended.
		const char* block = file->content + (MAX_STORAGE_NAME_LEN * i);
		if (decryptBlock(block, blockSize, expectedReadSize, 0, decrypted) != 0) {
			return 1;
		}
	}

	// zero everything past the kept data (validSize): the rest of a longer
	// block, or bytes cut off by a pending truncate
	size_t blockStart = (size_t)i * blockSize;
	if (blockStart + blockSize > plan->validSize) {
		size_t keep = plan->validSize > blockStart ? plan->validSize - blockStart : 0;
		memset(decrypted + keep, 0, decryptedBufSize - keep);
	}

	for (int j=0; j<file->pendingWrites.len; j++) {
		PendingWrite* pw = file->pendingWrites.objects[j];
		off_t relOffset = pw->offset - (off_t)blockStart;
		if (relOffset >= (off_t)blockSize || relOffset + (off_t)pw->size <= 0) {
			continue;
		}
		if (relOffset <= 0) {
			off_t bytesToCopy = (off_t)pw->size + relOffset;
			if (bytesToCopy > (off_t)blockSize) {
				bytesToCopy = blockSize;
			}
			memcpy(decrypted, pw->buf - relOffset, bytesToCopy);
		} else {
			off_t bytesToCopy = (off_t)pw->size;
			if (bytesToCopy > (off_t)blockSize - relOffset) {
				bytesToCopy = (off_t)blockSize - relOffset;
			}
			memcpy(decrypted + relOffset, pw->buf, bytesToCopy);
		}
	}

	size_t writeSize = plan->newSize - blockStart;
	if (writeSize > blockSize) {
		writeSize = blockSize;
	}
	// zero-padded to a multiple of BLOCK_PADDING (the block size is one),
	// so the size of the last block tells less; readers use the file's size
	size_t paddedSize = (writeSize + BLOCK_PADDING - 1) / BLOCK_PADDING * BLOCK_PADDING;
	memset(decrypted + writeSize, 0, paddedSize - writeSize);
	writeSize = paddedSize;
	// the name first: aes-gcm binds the block to it
	if (getRandomStorageFileName(name) != 0) {
		logPrintf(LOG_ERROR, "flushFile: getRandomStorageFileName failed\n");
		return 1;
	}
	size_t encryptedSize = getMaxEncryptedBlockSize(blockSize);
	int res = encryption->encrypt(EncrBlock, name, decrypted, writeSize,
		encrypted, &encryptedSize);
	if (res != 0) {
		logPrintf(LOG_ERROR, "flushFile: encrypt failed: %d\n", res);
		return 1;
	}
	res = destination->putStorageFile(name, encrypted, encryptedSize);
	if (res != 0) {
		logPrintf(LOG_ERROR, "flushFile: putStorageFile failed: %d\n", res);
		return 1;
	}
	return 0;
}

// Fills newContent with the names of the new blocks: those in
// plan->blocksToWrite are written, the others copied over from the file.
static int writeBlocks(FilesystemFile* file, const FlushPlan* plan, char* newContent)
{
	char* encrypted = malloc(getMaxEncryptedBlockSize(plan->newBlockSize));
	char* decrypted = malloc(plan->newBlockSize + DECRYPTED_BUFFER_MARGIN);
	if (encrypted == NULL || decrypted == NULL) {
		logPrintf(LOG_ERROR, "flushFile: malloc(): %s\n", strerror(errno));
		free(encrypted);
		free(decrypted);
		return 1;
	}

	int result = 0;
	for (int i=0; i<plan->newContentLen; i++) {
		char* name = newContent + (MAX_STORAGE_NAME_LEN * i);
		if (plan->blocksToWrite[i] == 0 && i < file->contentLen) {
			memcpy(name, file->content + (MAX_STORAGE_NAME_LEN * i), MAX_STORAGE_NAME_LEN);
		} else if (writeBlock(file, plan, i, decrypted, encrypted, name) != 0) {
			result = 1;
			break;
		}
	}

	free(encrypted);
	free(decrypted);
	return result;
}

// Frees the pending writes that were flushed, and keeps their parts from
// heldFrom on. Doesn't allocate: it runs after the action was written.
static void keepHeldWrites(FilesystemFile* file, size_t heldFrom)
{
	int kept = 0;
	file->pendingWritesSize = 0;
	for (int i=0; i<file->pendingWrites.len; i++) {
		PendingWrite* pw = file->pendingWrites.objects[i];
		if ((size_t)pw->offset + pw->size <= heldFrom) {
			free(pw->buf);
			free(pw);
			continue;
		}
		if ((size_t)pw->offset < heldFrom) {
			size_t cut = heldFrom - (size_t)pw->offset;
			memmove(pw->buf, pw->buf + cut, pw->size - cut);
			pw->size -= cut;
			pw->offset = (off_t)heldFrom;
		}
		// in their order: a later write wins where they overlap
		file->pendingWrites.objects[kept++] = pw;
		file->pendingWritesSize += pw->size;
	}
	file->pendingWrites.len = kept;
	if (kept == 0) {
		freeDynArray(&file->pendingWrites);
	} else {
		file->dirtyFlags |= DirtyFlagPendingWrite;
	}
}

// Writes the action for the new content (it takes newContent, also when it
// fails) and updates the file.
static int commitFlush(FilesystemFile* file, const FlushPlan* plan, char* newContent,
	uint64_t blocksConnection)
{
	// another client may have removed the file's directory
	if (recreatePendingDirs(file->parentDir) != 0) {
		free(newContent);
		return 1;
	}

	Action* newAction = calloc(1, sizeof(Action));
	if (newAction == NULL) {
		logPrintf(LOG_ERROR, "flushFile: malloc(): %s\n", strerror(errno));
		free(newContent);
		return 1;
	}
	newAction->time = getNewActionTime();
	newAction->actionType = (file->dirtyFlags & DirtyFlagPendingCreate)
		? ActionTypeAddFile
		: ActionTypeEditFile;
	newAction->path = getFullFilePath(file);
	if (newAction->path == NULL) {
		logPrintf(LOG_ERROR, "flushFile: getFullFilePath() failed: %s\n", strerror(errno));
		free(newContent);
		free(newAction);
		return 1;
	}
	newAction->content = newContent;
	newAction->contentLen = plan->newContentLen;
	newAction->size = plan->newSize;
	newAction->blockSize = plan->newBlockSize;

	if (encryptAndAddBlocksActionFile(newAction, blocksConnection) != 0) {
		logPrintf(LOG_ERROR, "flushFile: encryptAndAddActionFile failed\n");
		free(newContent);
		free(newAction->path);
		free(newAction);
		return 1;
	}
	addAction(newAction);

	if (file->dirtyFlags & DirtyFlagPendingCreate) {
		// the name was allocated when the file was created, from now on it
		// points into the action's path
		free((char*)file->name);
		file->name = path_lastPart(newAction->path);
	}
	file->mtime = microsecondsToNanoseconds(newAction->time);
	file->content = newAction->content;
	file->contentLen = newAction->contentLen;
	file->size = newAction->size;
	file->blockSize = newAction->blockSize;
	file->dirtyFlags = DirtyFlagNotDirty;
	if (plan->keepTrunc) {
		file->dirtyFlags |= DirtyFlagPendingTrunc;
	}
	file->flushAgainAt = 0;
	keepHeldWrites(file, plan->heldFrom);
	return 0;
}

// With unlock, bucseMutex is released while the blocks are written. Other
// operations on the file wait meanwhile, and actions from other clients aren't
// applied, so the file and its path stay as they are.
static int doFlushFile(FilesystemFile* file, int unlock, int mode)
{
	if (file->dirtyFlags == DirtyFlagNotDirty) {
		return 0;
	}
	// only a create or an extending truncate: left to another handle
	if ((mode & FLUSH_DEFER_EXTENSION) && file->pendingWrites.len == 0
		&& !((file->dirtyFlags & DirtyFlagPendingTrunc) && file->truncSize < file->size)) {
		return 0;
	}
	if (file->flushing) {
		logPrintf(LOG_ERROR, "flushFile: the file is being flushed already\n");
		return 1;
	}
	// the operations reject changes in readOnly mode, this is the last
	// guard against writing to the repository anyway
	if (confIsReadOnly()) {
		logPrintf(LOG_ERROR, "flushFile: cannot do that in readOnly mode\n");
		return -EROFS;
	}

	FlushPlan plan;
	if (planFlush(file, &plan, mode) != 0) {
		return 1;
	}
	if (plan.holdAll) {
		// tried again once more has been written
		free(plan.blocksToWrite);
		file->flushAgainAt = file->pendingWritesSize + HOLD_ALL_RETRY_SIZE;
		logPrintf(LOG_DEBUG, "flush file: no block is complete yet\n");
		return 0;
	}

	char* newContent = NULL;
	if (plan.newContentLen > 0) {
		newContent = malloc(plan.newContentLen * MAX_STORAGE_NAME_LEN);
		if (newContent == NULL) {
			logPrintf(LOG_ERROR, "flushFile: malloc(): %s\n", strerror(errno));
			free(plan.blocksToWrite);
			return 1;
		}
	}

	// 0: no new blocks
	uint64_t blocksConnection = 0;
	if (plan.blocksToWrite == NULL) {
		if (newContent) {
			memcpy(newContent, file->content, plan.newContentLen * MAX_STORAGE_NAME_LEN);
		}
	} else {
		if (unlock) {
			file->flushing = 1;
			flushesRunning++;
			pthread_mutex_unlock(&bucseMutex);
		}
		// blocks written before a reconnect may be lost, the action then
		// fails (see dest.h). Without bucseMutex: it may wait for the server.
		if (destination->getConnectionId != NULL) {
			blocksConnection = destination->getConnectionId();
		}
		int res = writeBlocks(file, &plan, newContent);
		if (unlock) {
			pthread_mutex_lock(&bucseMutex);
			flushesRunning--;
			file->flushing = 0;
			pthread_cond_broadcast(&flushDone);
		}
		free(plan.blocksToWrite);
		if (res != 0) {
			free(newContent);
			return 1;
		}
	}

	return commitFlush(file, &plan, newContent, blocksConnection);
}

int flushFile(FilesystemFile* file)
{
	return doFlushFile(file, 0, 0);
}

int flushFileUnlocking(FilesystemFile* file, int mode)
{
	return doFlushFile(file, 1, mode);
}

static int bucse_flush(const char *path, struct fuse_file_info *fi)
{
	logPrintf(LOG_DEBUG, "flush %s\n", path);

	FilesystemFile *file = NULL;

	int res = lookupFile(path, NULL, &file);
	if (res != 0) {
		return res;
	}
	if (file->flushing) {
		return RETRY_AFTER_FLUSH;
	}

	// every local change is written before close() returns: a pending
	// truncate or create too (not only writes), so that it isn't left to
	// the release, which the kernel sends after close() returns. While
	// another handle can write, a create or an extension is left to it.
	int otherWriters = file->writeHandles - (fi->fh ? 1 : 0);
	if (flushFileUnlocking(file, otherWriters > 0 ? FLUSH_DEFER_EXTENSION : 0) != 0) {
		return -EIO;
	}

	return 0;
}

int bucse_flush_guarded(const char *path, struct fuse_file_info *fi)
{
	pthread_mutex_lock(&bucseMutex);
	int result;
	while ((result = bucse_flush(path, fi)) == RETRY_AFTER_FLUSH) {
		waitForFlush();
	}
	pthread_mutex_unlock(&bucseMutex);
	return result;
}

