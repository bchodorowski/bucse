// needs <fuse_lowlevel.h>

// Runs libfuse's multi-threaded loop, with more worker threads than libfuse's
// default 10 if libfuse is 3.12 or newer, so that operations waiting for the
// network don't take all of them.
int fuseLoopMt(struct fuse_session *se, int cloneFd, unsigned int maxIdleThreads);
