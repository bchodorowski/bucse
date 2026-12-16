import os
import subprocess
import time
import random
import string
import argparse
import re
import shlex
import tarfile
import io
import atexit
import hashlib
import json
import signal
import sys

pid = os.getpid()

# temporary data files in tmp/, removed when the test exits (even if it fails)
tmpFiles = []
# logs in tmp/ (valgrind's, bucse-mount's output), removed only by
# testCleanup(), so they are kept when a test fails
logFiles = []


def removeTmpFiles():
    for tmpFile in tmpFiles:
        path = "tmp/%s" % tmpFile
        if os.path.exists(path):
            os.remove(path)

atexit.register(removeTmpFiles)
# on SIGTERM (e.g. allTests.sh being interrupted) exit normally, so that the
# atexit handlers run
signal.signal(signal.SIGTERM, lambda signum, frame: sys.exit(128 + signum))

argDebug = False
argValgrind = False
argSingleThread = False
argRepoPath = "."
argEncryption = "none"
argPassphrase = "12345"

valgrindProc = None

failOnError = False


def parseArgs():
    global argDebug
    global argValgrind
    global argRepoPath
    global argEncryption
    global argPassphrase
    global argSingleThread

    parser = argparse.ArgumentParser()
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--debug",
        help="Do not run bucse-mount, just print the command that is intended to be run so it can be started with a gdb manually, then wait for newline on stdin to continue execution.",
        action="store_true")
    group.add_argument("--valgrind",
        help="Use valgrind.",
        action="store_true")
    parser.add_argument("--single-thread",
        help="Mount with -s: FUSE runs one operation at a time.",
        action="store_true")
    parser.add_argument("--repo-path", "-r",
        help="Path where the repository will be placed.")
    parser.add_argument("--encryption", "-e",
        help="Encryption to be used. \"none\", \"aes\" or \"aes-gcm\".")
    parser.add_argument("--passphrase", "-p",
        help="Passphrase to be used.")
    args = parser.parse_args()
    if args.debug:
        argDebug = True
    if args.valgrind:
        argValgrind = True
    if args.single_thread:
        argSingleThread = True
    if args.repo_path:
        argRepoPath = args.repo_path
    if args.encryption:
        argEncryption = args.encryption
    if args.passphrase:
        argPassphrase = args.passphrase


# bucse-init arguments for the encryption: aes-gcm repositories with a low
# scrypt cost, since the default takes long under valgrind
def initArgs():
    if argEncryption == "aes-gcm":
        return ["-e", argEncryption, "--scrypt-n=1024"]
    return ["-e", argEncryption]


# bucse-mount arguments for the encryption: a repository that doesn't use
# aes-gcm is mounted only with -e and its encryption
def encryptionArgs():
    if argEncryption != "aes-gcm":
        return ["-e", argEncryption]
    return []


# bucse-mount arguments: the passphrase and encryptionArgs()
def mountArgs():
    return passphraseArgs() + encryptionArgs()


# What bucse-mount logs when the passphrase is wrong
def wrongPassphraseError():
    if argEncryption == "aes-gcm":
        return "the passphrase is wrong"
    return "Is the passphrase correct?"


# bucse-init / bucse-mount arguments that give them the passphrase: a file
# (in tmp/, readable only by us, removed when the test exits), not -p, which
# puts it on the command line
def passphraseArgs():
    filename = "passphrase_%d.txt" % pid
    path = "tmp/%s" % filename
    if filename not in tmpFiles:
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w") as f:
            f.write(argPassphrase + "\n")
        tmpFiles.append(filename)
    return ["-P", path]


def downloadTmp(url, filename, shasum):
    p = subprocess.run(["wget", "-O", "tmp/%s"%filename, url])
    p.check_returncode()

    p = subprocess.run(["shasum", "-c"], input=bytes("%s *tmp/%s\n"%(shasum, filename), 'UTF-8'))
    p.check_returncode()

    tmpFiles.append(filename)


# Unmounts the test directory. The kernel sends release requests for closed
# files asynchronously, so right after e.g. diff the mount may still be busy
# for a moment (especially under valgrind); retry for a while.
# mountDir: the test's mount directory by default; retried while it's busy
def unmount(mountDir = None):
    if mountDir is None:
        mountDir = "test_%d" % pid
    for _ in range(60):
        p = subprocess.run(["umount", mountDir])
        if p.returncode == 0:
            return
        time.sleep(0.5)
    p.check_returncode()


# Fails if the mount doesn't appear in time, or if mountProc (bucse-mount
# running in the foreground) exits without mounting, e.g. when it can't
# connect to the destination; it used to wait forever then.
def waitForRepoToBeMounted(mountDir, mountProc = None, timeout = 60):
    deadline = time.time() + timeout
    while True:
        mountProcess = subprocess.run(['mount'], check=True, capture_output=True)
        grepProcess = subprocess.run(['grep', os.path.realpath(mountDir)],
                              input=mountProcess.stdout, capture_output=True)
        if grepProcess.returncode == 0:
            return
        if mountProc is not None and mountProc.poll() is not None:
            raise Exception("bucse-mount exited (%d) without mounting %s"
                            % (mountProc.returncode, mountDir))
        if time.time() > deadline:
            raise Exception("%s not mounted after %d s" % (mountDir, timeout))
        time.sleep(0.2)


# bucse-mount arguments for --single-thread
def threadArgs():
    return ["-s"] if argSingleThread else []


# extraArgs: more bucse-mount arguments, e.g. FUSE options
def mountDirs(extraArgs = []):
    global argDebug
    global argValgrind
    global argRepoPath
    global argEncryption
    global argPassphrase
    global valgrindProc
    global failOnError

    p = subprocess.run(["mkdir", "test_%d_mirror" % pid])
    p.check_returncode()

    p = subprocess.run(["mkdir", "test_%d" % pid])
    p.check_returncode()

    # bucse-init creates only the repository directory, not its parents
    ssh = parseSshRepoPath()
    if ssh:
        sshArgs, repoPath = ssh
        subprocess.run(sshArgs + ["mkdir -p %s" % remoteShellPath(repoPath)], check=True)

    p = subprocess.run(["../bucse-init"] + initArgs() + passphraseArgs() + ["%s/test_%d_repo" % (argRepoPath, pid)])
    p.check_returncode()

    # check for new action files every second (the default is 10), so that
    # waitForActionsHandled() and waitForFiles() don't wait long
    argsList = ["../bucse-mount"] + mountArgs() + ["-i", "1", "-r", "%s/test_%d_repo" % (argRepoPath, pid), "test_%d" % pid] + threadArgs() + extraArgs

    if failOnError:
        argsList += ["-f", "-v 4"]

    # bucse-mount's output, checked for errors by verifyFailOnError() and kept
    # for debugging if the test fails; a file, not a pipe, so that a lot of
    # output can't block bucse-mount
    mountOutput = None
    if failOnError or argValgrind:
        logFiles.append("mount_%d.txt" % pid)
        mountOutput = open("tmp/mount_%d.txt" % pid, "wb")
    else:
        mountOutput = subprocess.DEVNULL

    if argDebug:
        print(" ".join(argsList + ["-f -v 4"]))
        input()
    elif argValgrind:
        argsList = ["valgrind", "--log-file=tmp/valgrind_%d.txt" % pid, "--error-exitcode=99", "--leak-check=full", "--show-leak-kinds=all", "--errors-for-leak-kinds=all", "--exit-on-first-error=no", "--num-callers=30"] + argsList + ["-f"]
        logFiles.append("valgrind_%d.txt" % pid)
        valgrindProc = subprocess.Popen(argsList, stdout=mountOutput, stderr=subprocess.STDOUT)
    elif failOnError:
        valgrindProc = subprocess.Popen(argsList, stdout=mountOutput, stderr=subprocess.STDOUT)
    else:
        p = subprocess.run(argsList)
        p.check_returncode()
    
    waitForRepoToBeMounted("test_%d" % pid, valgrindProc)


def mirrorCommand(args):
    args1 = []
    args2 = []

    for arg in args:
        args1.append(arg.replace("__TESTDIR__", "test_%d" % pid))
        args2.append(arg.replace("__TESTDIR__", "test_%d_mirror" % pid))

    p = subprocess.run(args1)
    p.check_returncode()

    p = subprocess.run(args2)
    p.check_returncode()

    global mirrorTree
    if mirrorTree is not None and len(args2) == 2 and args2[0] == "mkdir":
        mirrorTree[0].append(os.path.normpath(args2[1]))
    else:
        mirrorTree = None


def verifyWithMirror():
    global argValgrind
    global argRepoPath
    global argEncryption
    global argPassphrase
    global valgrindProc
    global failOnError

    p = subprocess.run(["sync"])
    p.check_returncode()

    p = subprocess.run(["diff", "-r", "test_%d_mirror" % pid, "test_%d" % pid])
    p.check_returncode()

    remount()

    p = subprocess.run(["diff", "-r", "test_%d_mirror" % pid, "test_%d" % pid])
    p.check_returncode()


# Waits for the bucse-mount started by mountDirs() (under valgrind, or with
# failOnError) to exit, and fails if it returned non-zero. Under valgrind,
# 255 means valgrind found an error (e.g. a leak); see its log.
def checkMountExit():
    valgrindProc.communicate()
    if valgrindProc.returncode != 0:
        logs = [path for path in ["tmp/valgrind_%d.txt" % pid, "tmp/mount_%d.txt" % pid]
                if os.path.exists(path)]
        raise Exception("bucse-mount returned %d, logs: %s"
                        % (valgrindProc.returncode, ", ".join(logs) or "none"))


# Unmounts and mounts the repository again, without reading any file, so
# that the new bucse-mount process starts with an empty cache.
# extraArgs: more bucse-mount arguments, e.g. -R
def remount(extraArgs = []):
    global argValgrind
    global argRepoPath
    global argPassphrase
    global valgrindProc
    global failOnError

    unmount()

    if argValgrind or failOnError:
        checkMountExit()

    p = subprocess.run(["../bucse-mount"] + mountArgs() + ["-r", "%s/test_%d_repo" % (argRepoPath, pid), "test_%d" % pid] + threadArgs() + extraArgs)
    p.check_returncode()

    waitForRepoToBeMounted("test_%d" % pid)


# Fails if bucse-mount logged an error. allowedErrors: substrings of error
# lines that the test expects.
def verifyFailOnError(printDebug = False, allowedErrors = []):
    global valgrindProc
    global failOnError

    if not failOnError:
        return

    unmount()

    checkMountExit()

    with open("tmp/mount_%d.txt" % pid, "rb") as f:
        output = f.read().decode("utf-8", errors="replace")

    if printDebug:
        print(output)

    # check for new action files every second (the default is 10), so that
    # waitForActionsHandled() and waitForFiles() don't wait long
    argsList = ["../bucse-mount"] + mountArgs() + ["-i", "1", "-r", "%s/test_%d_repo" % (argRepoPath, pid), "test_%d" % pid]
    if printDebug:
        argsList = argsList + ["-v", "4"]
    p = subprocess.run(argsList)
    p.check_returncode()

    errors = [line for line in output.splitlines()
              if line.startswith("[error]") and not any(a in line for a in allowedErrors)]
    if errors:
        raise Exception("There were errors: %s" % errors[:5])


def testCleanup():
    global argRepoPath

    unmount()

    p = subprocess.run(["rm", "-rf", "test_%d_mirror" % pid])
    p.check_returncode()

    removeRepo()

    p = subprocess.run(["rm", "-rf", "test_%d" % pid])
    p.check_returncode()

    removeTmpFiles()
    for logFile in logFiles:
        os.remove("tmp/%s" % logFile)


# Removes the test repository. Also used by allTests.sh to clean up after a
# failed test.
def removeRepo():
    ssh = parseSshRepoPath()
    if ssh:
        sshArgs, repoPath = ssh
        p = subprocess.run(sshArgs + ["rm -rf %s" % remoteShellPath("%s/test_%d_repo" % (repoPath, pid))])
    else:
        p = subprocess.run(["rm", "-rf", "%s/test_%d_repo" % (argRepoPath, pid)])
    p.check_returncode()


# Lists of the directories and files in the mirror, used to pick random paths.
# Rebuilt after any mirror change except a plain mkdir, which is tracked.
mirrorTree = None

def scanMirror():
    dirs = []
    files = []
    stack = ["test_%d_mirror" % pid]
    while stack:
        path = stack.pop()
        dirs.append(path)
        with os.scandir(path) as it:
            for entry in it:
                if entry.is_dir(follow_symlinks=False):
                    stack.append(entry.path)
                else:
                    files.append(entry.path)
    return dirs, files


def getMirrorTree():
    global mirrorTree
    if mirrorTree is None:
        mirrorTree = scanMirror()
    return mirrorTree


def getRandomPathInMirror():
    return random.choice(getMirrorTree()[0])


def getRandomFileInMirror():
    return random.choice(getMirrorTree()[1])


randomCharacters = string.ascii_letters + string.digits
def getRandomFileName():
    return ''.join(random.choices(randomCharacters, k=random.randint(1, 64)))


def getRandomNewFileName():
    while True:
        candidate = getRandomPathInMirror() + "/" + getRandomFileName()
        if not os.path.exists(candidate):
            return candidate.replace("test_%d_mirror" % pid, "__TESTDIR__", 1)


def getRandomExistingDirName():
            return getRandomPathInMirror().replace("test_%d_mirror" % pid, "__TESTDIR__", 1)


def getRandomExistingFileName():
            return getRandomFileInMirror().replace("test_%d_mirror" % pid, "__TESTDIR__", 1)


# Writes a file of random bytes to tmp/ and returns its name.
def writeRandomTmpFile(fileSize):
    fileName = getRandomFileName()
    while os.path.exists("tmp/" + fileName):
        fileName = getRandomFileName()

    with open("tmp/" + fileName, "wb") as f:
        remaining = fileSize
        while remaining > 0:
            chunk = min(remaining, 1024 * 1024)
            f.write(random.randbytes(chunk))
            remaining -= chunk

    tmpFiles.append(fileName)
    return fileName


def makeRandomTmpFile(size = 1024 * 1024, randomUpTo = True):
    if randomUpTo:
        size = random.randint(0, size)
    return writeRandomTmpFile(size)


# Fails at once if there isn't enough free disk space for a big test, instead
# of when the disk gets full (maybe hours later, with the test's output cut
# off). localBytes: what the test writes here (tmp/, the mirror); repoBytes:
# what bucse-mount stores in the repository, counted only if it's local.
def requireFreeSpace(localBytes, repoBytes):
    needed = localBytes
    if not parseSshRepoPath():
        needed += repoBytes
    st = os.statvfs(".")
    free = st.f_bavail * st.f_frsize
    if free < needed:
        raise Exception("Not enough free disk space: %.1f GB needed, %.1f GB free"
                        % (needed / 1e9, free / 1e9))


def makeRandomTmpFileKBytes(kBytesSize = 1024, randomUpTo = True):
    if randomUpTo:
        kBytesSize = random.randint(0, kBytesSize)
    return writeRandomTmpFile(kBytesSize * 1024)


def mirrorOpen(fileName):
    fileName1 = []
    fileName2 = []

    fileName1 = fileName.replace("__TESTDIR__", "test_%d" % pid)
    fileName2 = fileName.replace("__TESTDIR__", "test_%d_mirror" % pid)
    
    fd1 = os.open(fileName1, flags=os.O_RDWR)
    fd2 = os.open(fileName2, flags=os.O_RDWR)

    return fd1, fd2


def mirrorCreate(fileName):
    fileName1 = []
    fileName2 = []

    fileName1 = fileName.replace("__TESTDIR__", "test_%d" % pid)
    fileName2 = fileName.replace("__TESTDIR__", "test_%d_mirror" % pid)
    
    fd1 = os.open(fileName1, flags=os.O_CREAT|os.O_RDWR)
    fd2 = os.open(fileName2, flags=os.O_CREAT|os.O_RDWR)

    global mirrorTree
    mirrorTree = None

    return fd1, fd2


def mirrorRandomOp(fileName, fd, fdMirror):
    fileSize = os.stat(fdMirror).st_size

    op = random.choice(["read", "write"])
    if op == "read":
        begin = random.randint(0, fileSize-1)
        end = random.randint(begin, fileSize-1)
        opsize = end - begin
        if opsize == 0:
            return

        os.lseek(fd, begin, os.SEEK_SET)
        os.lseek(fdMirror, begin, os.SEEK_SET)

        buf1 = os.read(fd, opsize)
        buf2 = os.read(fdMirror, opsize)

        if buf1 != buf2:
            raise Exception("Read operation did not end with the same result. Filename %s, begin %d, size %d"%(fileName, begin, opsize))

    elif op == "write":
        begin = random.randint(0, fileSize-1)
        end = random.randint(begin, fileSize-1 + 1024*128)
        opsize = end - begin
        if opsize == 0:
            return

        os.lseek(fd, begin, os.SEEK_SET)
        os.lseek(fdMirror, begin, os.SEEK_SET)

        buf = random.randbytes(opsize)
        os.write(fd, buf)
        os.write(fdMirror, buf)

    print([op, begin, end, fileSize])


def mirrorOp(fileName, fd, fdMirror, op, size, offset):
    if op == "read":
        os.lseek(fd, offset, os.SEEK_SET)
        os.lseek(fdMirror, offset, os.SEEK_SET)

        buf1 = os.read(fd, size)
        buf2 = os.read(fdMirror, size)

        if buf1 != buf2:
            raise Exception("Read operation did not end with the same result. Filename %s, offset %d, size %d"%(fileName, offset, size))

    elif op == "write":
        os.lseek(fd, offset, os.SEEK_SET)
        os.lseek(fdMirror, offset, os.SEEK_SET)

        buf = random.randbytes(size)
        os.write(fd, buf)
        os.write(fdMirror, buf)

    elif op == "flush":
        os.fsync(fd)
        os.fsync(fdMirror)

    elif op == "truncate":
        os.ftruncate(fd, size)
        os.ftruncate(fdMirror, size)

    print([op, offset, size])


def mirrorClose(filename, fd, fdMirror):
    os.close(fd)
    os.close(fdMirror)


# Access to the files of the test repository, for both local and ssh
# destinations.

# Returns (ssh command prefix, path on the remote host) for an ssh repository
# path, or None for a local one.
def parseSshRepoPath():
    r = re.match(r'ssh://(.*?)(:(\d+))?/(.*)$', argRepoPath)
    if not r:
        return None
    hostname = r.groups()[0]
    port = r.groups()[2]
    sshArgs = ["ssh"]
    if port:
        sshArgs = sshArgs + ["-p", port]
    return sshArgs + [hostname], r.groups()[3]


# Quotes a remote path for the remote shell, leaving a leading ~/ unquoted so
# that it is expanded to the home directory.
def remoteShellPath(path):
    if path.startswith("~/"):
        return "~/" + shlex.quote(path[2:])
    return shlex.quote(path)


# Writes a file of the test repository. The data is written under a temporary
# name outside actions/ first and then renamed, so bucse-mount never sees a
# half-written file (copyActionPartially() writes a partial one on purpose).
def writeRepoFile(relPath, data):
    tmpName = "tmp_%d_%s" % (pid, os.path.basename(relPath))
    ssh = parseSshRepoPath()
    if ssh:
        sshArgs, repoPath = ssh
        repo = "%s/test_%d_repo" % (repoPath, pid)
        tmpPath = remoteShellPath("%s/%s" % (repo, tmpName))
        remotePath = remoteShellPath("%s/%s" % (repo, relPath))
        subprocess.run(sshArgs + ["cat > %s && mv %s %s" % (tmpPath, tmpPath, remotePath)], input=data, check=True)
    else:
        repo = "%s/test_%d_repo" % (argRepoPath, pid)
        with open("%s/%s" % (repo, tmpName), "wb") as f:
            f.write(data)
        os.rename("%s/%s" % (repo, tmpName), "%s/%s" % (repo, relPath))


def readRepoFile(relPath):
    ssh = parseSshRepoPath()
    if ssh:
        sshArgs, repoPath = ssh
        remotePath = remoteShellPath("%s/test_%d_repo/%s" % (repoPath, pid, relPath))
        return subprocess.run(sshArgs + ["cat %s" % remotePath], capture_output=True, check=True).stdout
    with open("%s/test_%d_repo/%s" % (argRepoPath, pid, relPath), "rb") as f:
        return f.read()


def listRepoDir(relPath):
    ssh = parseSshRepoPath()
    if ssh:
        sshArgs, repoPath = ssh
        remotePath = remoteShellPath("%s/test_%d_repo/%s" % (repoPath, pid, relPath))
        output = subprocess.run(sshArgs + ["ls -A %s" % remotePath], capture_output=True, check=True).stdout
        return output.decode("utf-8").split()
    return os.listdir("%s/test_%d_repo/%s" % (argRepoPath, pid, relPath))


# The total size of the files in a directory of the test repository, e.g.
# "storage"
def repoDirSize(relPath):
    ssh = parseSshRepoPath()
    if ssh:
        sshArgs, repoPath = ssh
        remotePath = remoteShellPath("%s/test_%d_repo/%s" % (repoPath, pid, relPath))
        output = subprocess.run(sshArgs + ["find %s -type f -exec cat {} + | wc -c" % remotePath],
                                capture_output=True, check=True).stdout
        return int(output.decode("utf-8").strip())
    total = 0
    for dirPath, dirNames, fileNames in os.walk("%s/test_%d_repo/%s" % (argRepoPath, pid, relPath)):
        for fileName in fileNames:
            total += os.path.getsize(os.path.join(dirPath, fileName))
    return total


# Sizes of the test repository's storage blocks, {name: bytes}
def storageSizes():
    ssh = parseSshRepoPath()
    if ssh:
        sshArgs, repoPath = ssh
        remotePath = remoteShellPath("%s/test_%d_repo/storage" % (repoPath, pid))
        output = subprocess.run(sshArgs + ["find %s -type f -printf '%%f %%s\\n'" % remotePath],
                                capture_output=True, check=True).stdout
        return {name: int(size) for name, size in
                (line.split() for line in output.decode("utf-8").splitlines())}
    storage = "%s/test_%d_repo/storage" % (argRepoPath, pid)
    return {name: os.path.getsize(os.path.join(storage, name)) for name in os.listdir(storage)}


# The most a stored block can be larger than the data in it: padding to
# BLOCK_PADDING (up to 15) and the encryption (aes 32, aes-gcm 56)
MAX_BLOCK_OVERHEAD = 15 + 56


# Asserts that the blocks stored since before ({name: bytes}, from
# storageSizes()) are `blocks` blocks holding `dataSize` bytes, plus up to
# `extra` bytes stored again (0: each byte is stored once)
def checkNewBlocks(before, blocks, dataSize, step = "", extra = 0):
    new = {name: size for name, size in storageSizes().items() if name not in before}
    total = sum(new.values())
    assert len(new) == blocks, "%s: %d blocks, expected %d" % (step, len(new), blocks)
    assert dataSize <= total <= dataSize + extra + blocks * MAX_BLOCK_OVERHEAD, \
        "%s: %d bytes stored for %d bytes of data in %d blocks" % (step, total, dataSize, blocks)


def deleteRepoFile(relPath):
    ssh = parseSshRepoPath()
    if ssh:
        sshArgs, repoPath = ssh
        remotePath = remoteShellPath("%s/test_%d_repo/%s" % (repoPath, pid, relPath))
        subprocess.run(sshArgs + ["rm -f %s" % remotePath], check=True)
    else:
        path = "%s/test_%d_repo/%s" % (argRepoPath, pid, relPath)
        if os.path.exists(path):
            os.remove(path)


# Encrypts data the way the repository's encryption backend does. type:
# "action", "repository" or "block" (name: its storage file name). The aes
# backend is compatible with `openssl enc` (see encryption/encr_aes.c), which
# checks it independently; aes-gcm uses bucseEncrypt, built from bucse's code.
def encryptForRepo(data, type = "action", name = None):
    if argEncryption == "none":
        return data
    if argEncryption == "aes-gcm":
        repositoryJson = "tmp/repository_%d.json" % pid
        if "repository_%d.json" % pid not in tmpFiles:
            with open(repositoryJson, "wb") as f:
                f.write(readRepoFile("repository.json"))
            tmpFiles.append("repository_%d.json" % pid)
        p = subprocess.run(["./bucseEncrypt", repositoryJson, passphraseArgs()[1], type]
                           + ([name] if name else []),
                           input=data, capture_output=True, check=True)
        return p.stdout
    if argEncryption == "aes":
        p = subprocess.run(["openssl", "enc", "-aes-256-cbc", "-pbkdf2", "-md", "sha1", "-iter", "1",
                            "-pass", "env:BUCSE_TEST_PASSPHRASE"],
                           input=data, capture_output=True, check=True,
                           env=dict(os.environ, BUCSE_TEST_PASSPHRASE=argPassphrase))
        return p.stdout
    raise Exception("Unsupported encryption: %s" % argEncryption)


# Action files in tests/data are plain JSON. These functions encrypt them with
# the repository's encryption backend and put them into the repository.

def readEncryptedAction(actionFile):
    with open(actionFile, "rb") as f:
        return encryptForRepo(f.read())


def copyAction(actionFile):
    writeRepoFile("actions/%s" % os.path.basename(actionFile), readEncryptedAction(actionFile))


# Copies the action files in the order of their time, as clients write them.
# Copying takes a while (especially to an ssh repository), so bucse-mount may
# see only some of the files at first: copied in another order, an older
# action could arrive after newer ones, which would then be undone and applied
# again (test39 tests that on purpose).
def copyActions(actionsDir):
    def actionTime(name):
        with open(os.path.join(actionsDir, name), "rb") as f:
            return min(action["time"] for action in json.load(f))
    for name in sorted(os.listdir(actionsDir), key=lambda name: (actionTime(name), name)):
        copyAction(os.path.join(actionsDir, name))


# Writes only the first part of an action file, as if its upload was interrupted.
def copyActionPartially(actionFile, fraction = 0.5):
    data = readEncryptedAction(actionFile)
    writeRepoFile("actions/%s" % os.path.basename(actionFile), data[:int(len(data) * fraction)])


# Packs (name, encrypted data) pairs of action files into tar data, like a
# maintenance tool packing action files does.
def makeActionsTar(actions):
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.USTAR_FORMAT) as tar:
        for name, data in actions:
            info = tarfile.TarInfo(name)
            info.size = len(data)
            info.mtime = int(time.time())
            tar.addfile(info, io.BytesIO(data))
    return buf.getvalue()


# Packs (encrypted) action files into one tar file in the repository.
def copyActionsAsTar(actionsDir, tarName):
    actions = [(name, readEncryptedAction(os.path.join(actionsDir, name)))
               for name in sorted(os.listdir(actionsDir))]
    writeRepoFile("actions/%s" % tarName, makeActionsTar(actions))


# Returns (name, encrypted data) of a new action file that adds a directory,
# or (actionType "addFile") an empty file.
def makeAddDirectoryAction(path, actionType = "addDirectory"):
    action = [{
        "time": int(time.time() * 1000000),
        "action": actionType,
        "path": path,
        "content": [],
        "size": 0,
        "blockSize": 0,
    }]
    data = json.dumps(action).encode("utf-8")
    return hashlib.sha1(data).hexdigest(), encryptForRepo(data)


# Sets the permissions of a file of the test repository.
def chmodRepoFile(relPath, mode):
    ssh = parseSshRepoPath()
    if ssh:
        sshArgs, repoPath = ssh
        remotePath = remoteShellPath("%s/test_%d_repo/%s" % (repoPath, pid, relPath))
        subprocess.run(sshArgs + ["chmod %o %s" % (mode, remotePath)], check=True)
    else:
        os.chmod("%s/test_%d_repo/%s" % (argRepoPath, pid, relPath), mode)


def deleteAction(actionName):
    deleteRepoFile("actions/%s" % actionName)


# Waits until all the given paths (relative to the mount) exist in the
# mounted repository.
def waitForFiles(paths, timeout = 30):
    deadline = time.time() + timeout
    while True:
        missing = [p for p in paths if not os.path.exists("test_%d/%s" % (pid, p))]
        if not missing:
            return
        if time.time() > deadline:
            raise Exception("Timeout waiting for %s" % missing)
        time.sleep(0.2)


markerCount = 0

# How long the kernel keeps the attributes and directory entries that FUSE
# returned (the attr_timeout and entry_timeout defaults, bucse-mount doesn't
# change them)
KERNEL_CACHE_TIMEOUT = 1.0

# Waits until bucse-mount has handled everything put into the repository so
# far. Adds a marker action (a new directory) and waits until the directory
# shows up: bucse-mount reads new action files in batches, so by then it has
# also read the ones written before the marker.
# bucse-mount doesn't invalidate what the kernel has cached when it applies
# another client's action, so e.g. a stat made just before shows the old
# times for up to KERNEL_CACHE_TIMEOUT. It also waits until that much time
# has passed since the marker was written (usually most of it has already).
def waitForActionsHandled(timeout = 30):
    global markerCount
    markerCount += 1
    name = "marker_%d" % markerCount
    actionName, data = makeAddDirectoryAction(name)
    written = time.monotonic()
    writeRepoFile("actions/%s" % actionName, data)
    waitForFiles([name], timeout)
    remaining = written + KERNEL_CACHE_TIMEOUT + 0.1 - time.monotonic()
    if remaining > 0:
        time.sleep(remaining)


# The writes of data[start:end] in pieces of chunk bytes, shuffled within
# windows of window pieces: like a copy whose writes are sent in parallel and
# arrive out of order (Windows Explorer copying into WSL). (offset, bytes)
# pairs, for FileHolder.pwriteMany().
def outOfOrderWrites(data, start, end, chunk, window):
    writes = []
    for windowStart in range(start, end, chunk * window):
        offsets = list(range(windowStart, min(windowStart + chunk * window, end), chunk))
        random.shuffle(offsets)
        writes += [(o, data[o:min(o + chunk, end)]) for o in offsets]
    return writes


# Keeps files open in a separate process, so that their local changes stay
# unflushed while the test runs subprocesses (openssl, ssh). FUSE flushes a
# file whenever a descriptor of it is closed, also a forked child's copy (they
# are closed when the child runs another program), and bucse-mount writes all
# of a file's local changes then. The holder process doesn't fork, so only its
# own calls close the files.
# The methods take the same arguments as the os functions and raise OSError
# the same way.
fileHolderScript = """
import json, os, sys
def pwriteMany(fd, writes):
    for offset, data in writes:
        os.pwrite(fd, data.encode("latin-1"), offset)
for line in sys.stdin:
    call = json.loads(line)
    if call[0] in ("write", "pwrite"):
        call[2] = call[2].encode("latin-1")
    try:
        if call[0] == "pwriteMany":
            result = pwriteMany(*call[1:])
        else:
            result = getattr(os, call[0])(*call[1:])
        print(json.dumps(["ok", result]), flush=True)
    except OSError as e:
        print(json.dumps(["error", e.errno, e.strerror]), flush=True)
"""


class FileHolder:
    def __init__(self):
        self.proc = subprocess.Popen([sys.executable, "-I", "-c", fileHolderScript],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        atexit.register(self.stop)

    def call(self, *args):
        self.proc.stdin.write(json.dumps(args) + "\n")
        self.proc.stdin.flush()
        reply = json.loads(self.proc.stdout.readline())
        if reply[0] != "ok":
            raise OSError(reply[1], reply[2])
        return reply[1]

    def open(self, path, flags, mode = 0o777):
        return self.call("open", path, flags, mode)

    def ftruncate(self, fd, size):
        self.call("ftruncate", fd, size)

    # data is bytes
    def write(self, fd, data):
        return self.call("write", fd, data.decode("latin-1"))

    def pwrite(self, fd, data, offset):
        return self.call("pwrite", fd, data.decode("latin-1"), offset)

    # writes: (offset, bytes) pairs, written in their order, one write each
    def pwriteMany(self, fd, writes):
        for i in range(0, len(writes), 1000):
            self.call("pwriteMany", fd, [(o, d.decode("latin-1")) for o, d in writes[i:i + 1000]])

    def close(self, fd):
        self.call("close", fd)

    # closes the files that are still open (by exiting)
    def stop(self):
        if self.proc.poll() is None:
            self.proc.stdin.close()
            self.proc.wait()
