// needs <errno.h>, <pthread.h>

// Returned by an operation that found its file being flushed: the guarded
// wrapper calls waitForFlush() and runs the operation again.
#define RETRY_AFTER_FLUSH (-EINPROGRESS)

// flushes writing blocks without bucseMutex; actions from other clients
// aren't applied meanwhile
extern int flushesRunning;

// A file is flushed once its pending writes reach either limit, so that
// writing a big file (e.g. cp of a multi-gigabyte one) doesn't keep all of
// it in memory. The size limit is the maximum block size (actions.h): writes
// that go on from where the last flush ended then fill whole blocks, and
// fewer partial blocks are stored and then replaced. The count limit keeps
// the overhead of many small writes down; sequential writes are merged into
// one pending write (write.c), so it's reached only by scattered ones.
#define MAX_PENDING_WRITES_SIZE (128 * 1024 * 1024)
#define MAX_PENDING_WRITES_COUNT 10240

// What a flush may leave in memory (see "Flushes while a file is written" in
// design.md); 0 writes every local change.
// Another handle that can write is open: a pending create or extending
// truncate isn't written on its own, and the file isn't extended past its data.
#define FLUSH_DEFER_EXTENSION 1
// The pending writes reached their limit: the blocks from the first one whose
// data isn't complete yet stay pending, unless too much would.
#define FLUSH_COMPLETE_BLOCKS 2

// both need bucseMutex held and file->flushing not set
int flushFile(FilesystemFile* file);
// releases bucseMutex while it writes the blocks; mode: FLUSH_* flags
int flushFileUnlocking(FilesystemFile* file, int mode);

// with bucseMutex held: waits until a flush that runs without it ends
void waitForFlush();
// whether a file in dir or below it is being flushed
int dirHasFlushingFile(FilesystemDir* dir);

int bucse_flush_guarded(const char *path, struct fuse_file_info *fi);
