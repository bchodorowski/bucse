// fuse_loop_cfg_set_max_threads() needs FUSE API 3.12; the rest of bucse
// uses the version given in the Makefile
#ifdef HAVE_FUSE_LOOP_CFG
#undef FUSE_USE_VERSION
#define FUSE_USE_VERSION 312
#endif

#include <errno.h>
#include <fuse_lowlevel.h>

#include "fuseLoop.h"

#define MAX_THREADS 64

int fuseLoopMt(struct fuse_session *se, int cloneFd, unsigned int maxIdleThreads)
{
#ifdef HAVE_FUSE_LOOP_CFG
	struct fuse_loop_config *config = fuse_loop_cfg_create();
	if (config == NULL) {
		return -ENOMEM;
	}
	fuse_loop_cfg_set_clone_fd(config, cloneFd);
	fuse_loop_cfg_set_idle_threads(config, maxIdleThreads);
	fuse_loop_cfg_set_max_threads(config, MAX_THREADS);
	int res = fuse_session_loop_mt(se, config);
	fuse_loop_cfg_destroy(config);
	return res;
#else
	struct fuse_loop_config config;
	config.clone_fd = cloneFd;
	config.max_idle_threads = maxIdleThreads;
	return fuse_session_loop_mt(se, &config);
#endif
}
