#!/bin/python3

# statfs (df) of the mountpoint reports the space of the filesystem the
# repository is on.

import bucseTests
import os
import subprocess


bucseTests.parseArgs()

pid = bucseTests.pid

bucseTests.mountDirs()


# (total bytes, available bytes) of the repository's filesystem
def repoSpace():
    ssh = bucseTests.parseSshRepoPath()
    if ssh:
        sshArgs, repoPath = ssh
        remotePath = bucseTests.remoteShellPath("%s/test_%d_repo" % (repoPath, pid))
        output = subprocess.run(sshArgs + ["stat -f -c '%%S %%b %%a' %s" % remotePath],
                                capture_output=True, check=True).stdout
        frsize, blocks, avail = (int(x) for x in output.split())
        return frsize * blocks, frsize * avail
    st = os.statvfs("%s/test_%d_repo" % (bucseTests.argRepoPath, pid))
    return st.f_frsize * st.f_blocks, st.f_frsize * st.f_bavail


st = os.statvfs("test_%d" % pid)
total, avail = repoSpace()
mountTotal = st.f_frsize * st.f_blocks
mountAvail = st.f_frsize * st.f_bavail
assert mountTotal == total, (mountTotal, total)
# other programs may write meanwhile
assert abs(mountAvail - avail) < 256 * 1024 * 1024, (mountAvail, avail)
assert mountAvail > 0

bucseTests.verifyFailOnError()
bucseTests.testCleanup()
