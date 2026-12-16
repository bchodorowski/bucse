#!/bin/python3

# An action file whose write fails partway (e.g. the disk or the quota is
# full) is removed, not left in actions/ to be rejected again forever. The
# failure is caused locally by a file size limit (ulimit -f) on bucse-mount.

import bucseTests
import os
import resource
import sys


bucseTests.parseArgs()

if bucseTests.parseSshRepoPath() or bucseTests.argDebug:
    print("skipped: needs a local repository and bucse-mount's pid")
    sys.exit(0)

bucseTests.failOnError = True
bucseTests.mountDirs()

mnt = "test_%d" % bucseTests.pid
LIMIT = 1024


# only the soft limit: a lowered hard limit can't be raised again
def setLimit(limit):
    pid = bucseTests.valgrindProc.pid
    hard = resource.prlimit(pid, resource.RLIMIT_FSIZE)[1]
    resource.prlimit(pid, resource.RLIMIT_FSIZE, (limit, hard))


# an action file with a path this long is larger than LIMIT
deep = mnt
for name in "abcd":
    deep += "/" + name * 250
    os.mkdir(deep)

actionsBefore = set(bucseTests.listRepoDir("actions"))
setLimit(LIMIT)
try:
    # a short action still fits
    os.mkdir("%s/short" % mnt)
    try:
        os.mkdir(deep + "/e")
        raise Exception("mkdir succeeded")
    except OSError:
        pass
finally:
    setLimit(resource.RLIM_INFINITY)

added = set(bucseTests.listRepoDir("actions")) - actionsBefore
assert len(added) == 1, "%d action files added, expected 1" % len(added)

os.mkdir(deep + "/e")

# unmounts, checks the log, and mounts again
bucseTests.verifyFailOnError(allowedErrors = [
    "File too large",
    "writeWholeFile",
    "destLocalAddActionFile",
    "encryptAndAddActionFile failed",
])
assert os.path.isdir(deep + "/e") and os.path.isdir("%s/short" % mnt)
bucseTests.testCleanup()
