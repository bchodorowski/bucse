#!/bin/python3

# For an ssh:// repository, bucse-mount -o ssh_known_hosts=FILE (-H FILE,
# --ssh-known-hosts=FILE; bucse-init -H and --ssh-known-hosts) check the
# server's host key against FILE only: an unknown host fails without asking
# on stdin, and FILE isn't written. Without it, an unknown host is asked about
# only if stdin is a terminal (it may hold the passphrase, with -P -).

import bucseTests
import os
import re
import subprocess


bucseTests.parseArgs()

pid = bucseTests.pid

if not bucseTests.parseSshRepoPath():
    print("not an ssh repository, nothing to test")
    exit(0)

bucseTests.mountDirs()

repo = "%s/test_%d_repo" % (bucseTests.argRepoPath, pid)
mountpoint = "tmp/test54_mount_%d" % pid
os.mkdir(mountpoint)

# the host as known_hosts names it
r = re.match(r'ssh://(?:[^@/]*@)?([^:/]*)(?::(\d+))?/', bucseTests.argRepoPath)
hostName = r.group(1) if r.group(2) in (None, "22") else "[%s]:%s" % (r.group(1), r.group(2))


def tmpFile(name, content = None):
    bucseTests.tmpFiles.append("test54_%s_%d" % (name, pid))
    path = "tmp/test54_%s_%d" % (name, pid)
    if content is not None:
        with open(path, "w") as f:
            f.write(content)
    return path


def run(args):
    if bucseTests.argValgrind:
        # only memory errors, a failed mount may leave things allocated
        args = ["valgrind", "--error-exitcode=99", "--leak-check=no"] + args
    # "yes" on stdin: an unknown host must not be accepted from it
    p = subprocess.run(args, capture_output=True, input=b"yes\n", timeout=60)
    output = (p.stdout + p.stderr).decode("utf-8", errors="replace")
    assert p.returncode != 99, output
    return p.returncode, output


def mountFails(option, expectedErrors):
    rc, output = run(["../bucse-mount"] + bucseTests.mountArgs() + option
        + ["-r", repo, "-f", mountpoint])
    assert rc != 0 and any(e in output for e in expectedErrors), (option, output)


try:
    # unknown: not asked about, not added
    empty = tmpFile("empty", "")
    mountFails(["-H", empty], ["the server's host key isn't in the known hosts file"])
    rc, output = run(["../bucse-init"] + bucseTests.initArgs() + bucseTests.passphraseArgs()
        + ["--ssh-known-hosts=" + empty, "%s/test_%d_repo2" % (bucseTests.argRepoPath, pid)])
    assert rc != 0 and "the server's host key isn't in the known hosts file" in output, output
    assert os.path.getsize(empty) == 0

    missing = tmpFile("missing")
    mountFails(["--ssh-known-hosts=" + missing], ["the server's host key isn't in the known hosts file"])
    assert not os.path.exists(missing)

    # another key for the host
    key = tmpFile("key")
    tmpFile("key.pub")
    subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", key],
        check=True, stdin=subprocess.DEVNULL)
    with open(key + ".pub") as f:
        keyType, keyData = f.read().split()[:2]
    wrong = tmpFile("wrong", "%s %s %s\n" % (hostName, keyType, keyData))
    mountFails(["-o", "ssh_known_hosts=" + wrong],
        ["Host key for server changed", "another type of key exists"])

    # the host's entries from ~/.ssh/known_hosts
    p = subprocess.run(["ssh-keygen", "-F", hostName, "-f", os.path.expanduser("~/.ssh/known_hosts")],
        capture_output=True, text=True)
    entries = [line for line in p.stdout.splitlines() if line and not line.startswith("#")]
    if not entries:
        print("%s isn't in ~/.ssh/known_hosts, not testing a known host" % hostName)
    else:
        known = tmpFile("known", "\n".join(entries) + "\n")
        subprocess.run(["../bucse-mount"] + bucseTests.mountArgs()
            + ["-o", "ssh_known_hosts=" + known, "-r", repo, mountpoint],
            check=True, stdin=subprocess.DEVNULL, timeout=60)
        bucseTests.waitForRepoToBeMounted(mountpoint)
        bucseTests.unmount(mountpoint)

    # without -H, an unknown host (another address of localhost) isn't asked
    # about when stdin isn't a terminal
    knownHosts = os.path.expanduser("~/.ssh/known_hosts")
    unknown = None
    if r.group(1) == "localhost":
        for address in ["127.0.0.1", "127.0.0.2"]:
            p = subprocess.run(["ssh-keygen", "-F", address, "-f", knownHosts],
                capture_output=True)
            if p.returncode != 0:
                unknown = address
                break
    if unknown is None:
        print("no unknown address of the ssh host, not testing an unknown host without -H")
    else:
        with open(knownHosts, "rb") as f:
            knownBefore = f.read()
        unknownRepo = bucseTests.argRepoPath.replace("localhost", unknown, 1) \
            + "/test_%d_repo" % pid
        rc, output = run(["../bucse-mount"] + bucseTests.mountArgs()
            + ["-r", unknownRepo, "-f", mountpoint])
        assert rc != 0 and "stdin isn't a terminal" in output, output
        with open(knownHosts, "rb") as f:
            assert f.read() == knownBefore
finally:
    os.rmdir(mountpoint)

bucseTests.testCleanup()
