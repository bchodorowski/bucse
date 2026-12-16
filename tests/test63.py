#!/bin/python3

# -o space_reserve: statfs (df) reports P% of the space plus SIZE as used,
# so that programs that check the free space first leave room for bucse's own
# files. 1. Invalid values are refused; 2. 2%+256M; 3. a reserve larger than
# what is free reports nothing free; 4. 0% is no reserve.

import bucseTests
import os
import subprocess


bucseTests.parseArgs()

pid = bucseTests.pid
MB = 1024 * 1024
# other programs may write meanwhile
SLACK = 64 * MB

# 1.
repo = "%s/test_%d_repo" % (bucseTests.argRepoPath, pid)
bucseTests.mountDirs()
mountpoint = "tmp/test63_mount_%d" % pid
os.mkdir(mountpoint)
try:
    for value in ["", "abc", "2%+", "+2%", "51%", "2%+3%", "256M+2%", "256M+1G", "5Q", "2.5%",
                  "-1%", "99999999999999999999", "20000000T"]:
        p = subprocess.run(["../bucse-mount"] + bucseTests.passphraseArgs() + ["-r", repo, "-f",
                           "-o", "space_reserve=" + value, mountpoint],
                           capture_output=True, timeout=30)
        assert p.returncode != 0, "%r accepted" % value
        assert b"invalid space reserve" in p.stdout + p.stderr, "%r: %s" % (value, p.stdout + p.stderr)
finally:
    os.rmdir(mountpoint)


# (block size, blocks, free blocks, available blocks) of the repository's
# filesystem
def repoSpace():
    ssh = bucseTests.parseSshRepoPath()
    if ssh:
        sshArgs, repoPath = ssh
        remotePath = bucseTests.remoteShellPath("%s/test_%d_repo" % (repoPath, pid))
        output = subprocess.run(sshArgs + ["stat -f -c '%%S %%b %%f %%a' %s" % remotePath],
                                capture_output=True, check=True).stdout
        return tuple(int(x) for x in output.split())
    st = os.statvfs(repo)
    return st.f_frsize, st.f_blocks, st.f_bfree, st.f_bavail


# asserts the mount's free and available bytes are the repository's less
# reserve bytes (at least 0)
def check(reserve, step):
    st = os.statvfs("test_%d" % pid)
    frsize, blocks, free, avail = repoSpace()
    assert st.f_frsize * st.f_blocks == frsize * blocks, step
    for name, mounted, actual in [("free", st.f_bfree, free), ("available", st.f_bavail, avail)]:
        want = max(0, actual * frsize - reserve)
        got = mounted * st.f_frsize
        assert abs(got - want) < SLACK, "%s: %s %d, expected %d" % (step, name, got, want)


# 2.
bucseTests.remount(["-o", "space_reserve=2%+256M"])
frsize, blocks = repoSpace()[:2]
check(frsize * blocks * 2 // 100 + 256 * MB, "2%+256M")

# 3.
bucseTests.remount(["-o", "space_reserve=1000T"])
st = os.statvfs("test_%d" % pid)
assert st.f_bfree == 0 and st.f_bavail == 0 and st.f_blocks > 0, st

# 4.
bucseTests.remount(["-o", "space_reserve=0%"])
check(0, "0%")

bucseTests.verifyFailOnError()
bucseTests.testCleanup()
