#!/bin/python3

# Reads waiting for a slow ssh server don't block listing a directory: they
# used to take all of libfuse's 10 worker threads, and the tick thread waited
# for the ssh session with the global lock held. Only tested with the ssh
# destination (the server's sftp-server is stopped with SIGSTOP meanwhile),
# and not with --single-thread.

import bucseTests
import os
import subprocess
import threading


bucseTests.parseArgs()

bucseTests.mountDirs()
ssh = bucseTests.parseSshRepoPath()
if not ssh or bucseTests.argSingleThread:
    print("not an ssh repository, or single-threaded: nothing to test")
    bucseTests.testCleanup()
    exit(0)
sshArgs, _ = ssh

mountDir = "test_%d" % bucseTests.pid
files = {}
for i in range(20):
    path = "%s/file%d" % (mountDir, i)
    files[path] = os.urandom(200 * 1024)
    with open(path, "wb") as f:
        f.write(files[path])

# empty cache
bucseTests.remount()

# the newest sftp-server is the one of bucse-mount's connection
PKILL = "pkill -%s -n -x sftp-server"
subprocess.run(sshArgs + [PKILL % "STOP"], check=True)
# started now: forking while the files are open would flush them (on close
# in the child), which needs a free worker thread too
resumer = subprocess.Popen(sshArgs + ["read x; " + PKILL % "CONT"], stdin=subprocess.PIPE)

errors = []

def reader(path):
    try:
        with open(path, "rb") as f:
            if f.read() != files[path]:
                errors.append("%s: wrong data" % path)
    except Exception as e:
        errors.append("%s: %r" % (path, e))

listed = []

def lister():
    listed.append(sorted(os.listdir(mountDir)))

try:
    readers = [threading.Thread(target=reader, args=(p,)) for p in files]
    for t in readers:
        t.start()
    # (no way to see when the reads are waiting in bucse-mount)
    threading.Event().wait(2)
    listerThread = threading.Thread(target=lister)
    listerThread.start()
    listerThread.join(10)
    blocked = listerThread.is_alive()
finally:
    resumer.communicate(b"\n")

listerThread.join()
for t in readers:
    t.join()

assert not blocked, "listing the directory blocked while reads waited for the server"
assert listed[0] == sorted(os.path.basename(p) for p in files), listed
assert not errors, errors

bucseTests.testCleanup()
