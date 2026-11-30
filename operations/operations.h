extern pthread_mutex_t bucseMutex;

// Both write an action file. Before writing it they make room for the
// actions with reserveActions(), so the caller's addAction() can't fail.
int encryptAndAddActionFile(Action* newAction);
// writes all of newActions in one action file, so every client applies
// them together (or none of them, if the file never gets complete)
int encryptAndAddActionFiles(Action** newActions, size_t count);

// Writes an addDirectory action for dir and each of its parents that has
// pendingCreate set (another client removed them while they held local data),
// topmost first. Call it before writing an action for anything inside dir.
int recreatePendingDirs(FilesystemDir* dir);

// Copies bytes [offset, expectedReadSize) of a decrypted block to dst. The
// block comes from the cache, or from the destination (then it is cached);
// concurrent calls for the same block fetch it once. A block longer than
// maxBlockSize or shorter than expectedReadSize bytes is rejected: a valid
// block is never longer than the file's block size, and it holds the file's
// data up to the file's size. Thread-safe; call it without bucseMutex when
// possible, since it may wait for the network.
int decryptBlock(const char* block, size_t maxBlockSize, size_t expectedReadSize,
	size_t offset, char* dst);
