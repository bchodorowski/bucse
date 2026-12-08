#!/bin/python3

# bucse-mount -o log_file=FILE logs to FILE (appended to, created with mode
# 0600) instead of stdout, also when it runs in the background, and so do
# libfuse's messages. Also -l FILE and --log-file=FILE.

import bucseTests
import os
import stat
import subprocess


bucseTests.parseArgs()

bucseTests.mountDirs()

pid = bucseTests.pid
repo = "%s/test_%d_repo" % (bucseTests.argRepoPath, pid)
# relative: opened before bucse-mount changes to / in the background
logPath = "tmp/test52_log_%d.txt" % pid
# kept if the test fails
bucseTests.logFiles.append("test52_log_%d.txt" % pid)

# in the background (remount() doesn't give -f)
bucseTests.remount(["-v", "3", "-o", "log_file=" + logPath])
os.mkdir("test_%d/logged" % pid)
bucseTests.remount()
with open(logPath) as f:
    log = f.read()
assert "[debug]: mkdir /logged\n" in log, log
assert stat.S_IMODE(os.stat(logPath).st_mode) == 0o600, oct(os.stat(logPath).st_mode)

# appended to; libfuse's messages go there too
mountpoint = "tmp/test52_mount_%d" % pid
os.mkdir(mountpoint)
try:
    p = subprocess.run(["../bucse-mount"] + bucseTests.mountArgs()
        + ["-l", logPath, "-o", "no_such_option", "-r", repo, "-f", mountpoint],
        capture_output=True, timeout=60)
    assert p.returncode != 0, p
    assert p.stdout == b"" and p.stderr == b"", p
    with open(logPath) as f:
        log2 = f.read()
    assert log2.startswith(log), log2
    assert "[error]: fuse: unknown option(s): `-o no_such_option'" in log2, log2

    # a log file that can't be opened
    p = subprocess.run(["../bucse-mount"] + bucseTests.mountArgs()
        + ["--log-file=tmp/no_such_dir_%d/log" % pid, "-r", repo, "-f", mountpoint],
        capture_output=True, timeout=60)
    assert p.returncode == 2, p
    assert b"can't open the log file" in p.stdout, p
finally:
    os.rmdir(mountpoint)

bucseTests.testCleanup()
