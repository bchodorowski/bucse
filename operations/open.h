// needs <fuse.h> and filesystem.h

// bucse_open() expects bucseMutex to be held, bucse_open_guarded() locks it
int bucse_open(const char *path, struct fuse_file_info *fi);
int bucse_open_guarded(const char *path, struct fuse_file_info *fi);

// Counts a handle that can write in file->writeHandles, and marks it in fi->fh
// for the flush and the release
void noteOpenedHandle(FilesystemFile* file, struct fuse_file_info *fi);
