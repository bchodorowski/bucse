#!/bin/python3

# For an ssh:// repository, bucse-mount -o ssh_identity=FILE (-k FILE,
# --ssh-identity=FILE; bucse-init -k and --ssh-identity) log in with that private key only, not with the ssh
# agent or the default keys in ~/.ssh. An encrypted key isn't supported.

import bucseTests
import os
import subprocess


bucseTests.parseArgs()

pid = bucseTests.pid

if not bucseTests.parseSshRepoPath():
    print("not an ssh repository, nothing to test")
    exit(0)

bucseTests.mountDirs()

repo = "%s/test_%d_repo" % (bucseTests.argRepoPath, pid)
mountpoint = "tmp/test53_mount_%d" % pid
os.mkdir(mountpoint)
# without the ssh agent
env = dict(os.environ)
env.pop("SSH_AUTH_SOCK", None)


def makeKey(name, passphrase):
    path = "tmp/test53_%s_%d" % (name, pid)
    bucseTests.tmpFiles += [os.path.basename(path), os.path.basename(path) + ".pub"]
    subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", passphrase, "-f", path],
        check=True, stdin=subprocess.DEVNULL)
    return path


def run(args):
    if bucseTests.argValgrind:
        # only memory errors, a failed mount may leave things allocated
        args = ["valgrind", "--error-exitcode=99", "--leak-check=no"] + args
    p = subprocess.run(args, capture_output=True, stdin=subprocess.DEVNULL, env=env,
        timeout=60)
    output = (p.stdout + p.stderr).decode("utf-8", errors="replace")
    assert p.returncode != 99, output
    return p.returncode, output


def mountFails(identity, expectedError):
    rc, output = run(["../bucse-mount"] + bucseTests.mountArgs()
        + ["-o", "ssh_identity=" + identity, "-r", repo, "-f", mountpoint])
    assert rc != 0 and expectedError in output, (identity, output)


try:
    # a key the server doesn't know: the agent and ~/.ssh aren't tried
    unknownKey = makeKey("unknownKey", "")
    mountFails(unknownKey, "didn't accept the key " + unknownKey)
    rc, output = run(["../bucse-init"] + bucseTests.initArgs() + bucseTests.passphraseArgs()
        + ["--ssh-identity=" + unknownKey, "%s/test_%d_repo2" % (bucseTests.argRepoPath, pid)])
    assert rc != 0 and "didn't accept the key " + unknownKey in output, output

    rc, output = run(["../bucse-mount"] + bucseTests.mountArgs()
        + ["-k", "tmp/test53_noSuchKey_%d" % pid, "-r", repo, "-f", mountpoint])
    assert rc != 0 and "can't read the ssh key" in output, output
    rc, output = run(["../bucse-init"] + bucseTests.initArgs() + bucseTests.passphraseArgs()
        + ["-k", "tmp/test53_noSuchKey_%d" % pid, "%s/test_%d_repo2" % (bucseTests.argRepoPath, pid)])
    assert rc != 0 and "can't read the ssh key" in output, output
    mountFails(makeKey("encryptedKey", "secret"), "is encrypted, which ssh_identity doesn't support")

    # a key the server knows, if there is an unencrypted one in ~/.ssh
    knownKey = None
    for name in ["id_ed25519", "id_ecdsa", "id_rsa"]:
        path = os.path.expanduser("~/.ssh/" + name)
        if os.path.exists(path) and subprocess.run(["ssh-keygen", "-y", "-P", "", "-f", path],
                capture_output=True).returncode == 0:
            knownKey = path
            break
    if knownKey is None:
        print("no unencrypted key in ~/.ssh, not testing a successful login")
    else:
        subprocess.run(["../bucse-mount"] + bucseTests.mountArgs()
            + ["--ssh-identity=" + knownKey, "-r", repo, mountpoint],
            check=True, env=env, stdin=subprocess.DEVNULL, timeout=60)
        bucseTests.waitForRepoToBeMounted(mountpoint)
        bucseTests.unmount(mountpoint)
finally:
    os.rmdir(mountpoint)

bucseTests.testCleanup()
