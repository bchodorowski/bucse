// needs <errno.h>, <pthread.h>

// Returned by an operation that found its file being flushed: the guarded
// wrapper calls waitForFlush() and runs the operation again.
#define RETRY_AFTER_FLUSH (-EINPROGRESS)

// flushes writing blocks without bucseMutex; actions from other clients
// aren't applied meanwhile
extern int flushesRunning;

// both need bucseMutex held and file->flushing not set
int flushFile(FilesystemFile* file);
// releases bucseMutex while it writes the blocks
int flushFileUnlocking(FilesystemFile* file);

// with bucseMutex held: waits until a flush that runs without it ends
void waitForFlush();
// whether a file in dir or below it is being flushed
int dirHasFlushingFile(FilesystemDir* dir);

int bucse_flush_guarded(const char *path, struct fuse_file_info *fi);
