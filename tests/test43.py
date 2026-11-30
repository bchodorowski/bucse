#!/bin/python3

# New action files are found as soon as they are complete when the actions
# directory is watched (inotify; for ssh, inotifywait on the server, when it
# has it), without listing the directory, which is listed only every
# full_check_interval (-I) seconds then. Without a watch (-o no_watch, or
# after the watch failed, e.g. because actions/ was replaced), the directory
# is listed every check_interval seconds. A full check interval smaller than
# 1 second is refused.

import bucseTests
import os
import subprocess


bucseTests.parseArgs()


bucseTests.failOnError = True


def repoShell(command, data = None):
    ssh = bucseTests.parseSshRepoPath()
    if ssh:
        sshArgs, repoPath = ssh
        repo = bucseTests.remoteShellPath("%s/test_%d_repo" % (repoPath, bucseTests.pid))
        return subprocess.run(sshArgs + ["cd %s && %s" % (repo, command)], input=data,
                              capture_output=True, check=True).stdout
    return subprocess.run(command, shell=True, input=data, capture_output=True, check=True,
                          cwd="%s/test_%d_repo" % (bucseTests.argRepoPath, bucseTests.pid)).stdout


def readLog(path):
    with open(path, "rb") as f:
        return f.read().decode("utf-8", errors="replace")


# Writes an action file directly under its name (not renamed into actions/
# like writeRepoFile() does), as bucse-mount writes them.
def writeActionInPlace(path):
    name, data = bucseTests.makeAddDirectoryAction(path)
    repoShell("cat > actions/%s" % name, data)


# full_check_interval: list only every 1000 s while watching; check_interval:
# list every second without a watch
bucseTests.mountDirs(["-I", "1000"])
mountLog = "tmp/mount_%d.txt" % bucseTests.pid

# (repoShell() needs the repository, so only after mountDirs())
canWatch = True
if bucseTests.parseSshRepoPath():
    canWatch = repoShell("command -v inotifywait || true").strip() != b""
    if not canWatch:
        print("the ssh server has no inotifywait, only the fallback is tested")

# 1. -I below 1 is refused
repo = "%s/test_%d_repo" % (bucseTests.argRepoPath, bucseTests.pid)
mountpoint = "tmp/test43_mount_%d" % bucseTests.pid
os.mkdir(mountpoint)
try:
    for option in [["-I", "0"], ["-o", "full_check_interval=-1"]]:
        p = subprocess.run(["../bucse-mount"] + bucseTests.passphraseArgs() + ["-r", repo, "-f"]
                           + option + [mountpoint],
                           capture_output=True, timeout=30)
        assert p.returncode != 0, "%s accepted" % option
        assert b"full check interval must be at least 1 second" in p.stdout + p.stderr, \
            "%s: %s" % (option, p.stdout + p.stderr)
finally:
    os.rmdir(mountpoint)

# 2. Watched: files are found without a listing, both written in place
# (closed after writing) and renamed into actions/ (waitForActionsHandled())
if canWatch:
    assert "[note]: watching for new action files" in readLog(mountLog), readLog(mountLog)
else:
    assert "can't watch for new action files" in readLog(mountLog), readLog(mountLog)
writeActionInPlace("inPlace")
bucseTests.waitForFiles(["inPlace"])
bucseTests.waitForActionsHandled()

# 3. actions/ is replaced by a new directory, which the watch doesn't see:
# the watch fails, and new files are found by listing every second
repoShell("mv actions actions.old && mkdir actions && "
          "find actions.old -type f -exec mv {} actions/ \\; && rmdir actions.old")
writeActionInPlace("afterReplace")
bucseTests.waitForFiles(["afterReplace"])
bucseTests.waitForActionsHandled()
if canWatch:
    assert "watching for new action files failed" in readLog(mountLog), readLog(mountLog)

bucseTests.verifyFailOnError(True)

# 4. -o no_watch (-W): listed every second
bucseTests.unmount()
noWatchLog = "tmp/test43_nowatch_%d.txt" % bucseTests.pid
with open(noWatchLog, "wb") as out:
    proc = subprocess.Popen(["../bucse-mount"] + bucseTests.passphraseArgs()
                            + ["-r", repo, "-f", "-W", "-i", "1", "-I", "1000",
                               "test_%d" % bucseTests.pid],
                            stdout=out, stderr=subprocess.STDOUT)
bucseTests.waitForRepoToBeMounted("test_%d" % bucseTests.pid, proc)
writeActionInPlace("noWatch")
bucseTests.waitForFiles(["noWatch"])
output = readLog(noWatchLog)
assert "not watching for new action files (no_watch)" in output, output
assert "[error]" not in output, output

bucseTests.testCleanup()
proc.wait(timeout=60)
os.remove(noWatchLog)
