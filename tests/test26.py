#!/bin/python3

# bucse-init fails (non-zero exit code) without a repository argument, with an
# option that is missing its argument (and says so), with an invalid
# --scrypt-n, and when it can't create the repository. It warns that aes is
# weak and that a passphrase under 12 characters may be guessed, and notes
# that bucse-mount needs -e for a repository that doesn't use aes-gcm.

import bucseTests
import os
import subprocess


bucseTests.parseArgs()


def init(args):
    p = subprocess.run(["../bucse-init"] + args, capture_output=True)
    return p.returncode, p.stdout.decode()

repo = "%s/test_%d_repo" % (bucseTests.argRepoPath, bucseTests.pid)

# bucse-init creates only the repository directory, not its parents
ssh = bucseTests.parseSshRepoPath()
if ssh:
    sshArgs, repoPath = ssh
    subprocess.run(sshArgs + ["mkdir -p %s" % bucseTests.remoteShellPath(repoPath)], check=True)

try:
    # no repository
    code, out = init(["-e", "none"])
    assert code != 0, out
    assert "No repository given" in out, out

    # an option without its argument
    for option in ["-p", "-P", "-e", "-n", "-c"]:
        code, out = init([option])
        assert code != 0, (option, out)
        assert "Option %s requires an argument" % option in out, (option, out)

    # an unknown option
    code, out = init(["-x", repo])
    assert code != 0, out
    assert "Unknown option `-x'" in out, out

    # an invalid scrypt cost: not a number, or not a power of 2 in range
    if bucseTests.argEncryption == "aes-gcm":
        for n in ["abc", "1000", "512", str(1 << 21)]:
            code, out = init(["-e", "aes-gcm", "--scrypt-n=" + n]
                + bucseTests.passphraseArgs() + [repo])
            assert code != 0, (n, out)
            assert "scrypt" in out, (n, out)
        bucseTests.removeRepo()

    # a repository that can be created
    code, out = init(bucseTests.initArgs()
        + bucseTests.passphraseArgs() + [repo])
    assert code == 0, out
    assert ("the aes encryption is weak" in out) == (bucseTests.argEncryption == "aes"), out
    assert ("bucse-mount needs -e %s" % bucseTests.argEncryption in out) \
        == (bucseTests.argEncryption != "aes-gcm"), out
    # the tests' passphrase is short
    assert ("the passphrase is shorter than 12 characters" in out) \
        == (bucseTests.argEncryption != "none"), out

    # 12 characters (one of them 2 bytes in UTF-8): no warning, 11: a warning
    if bucseTests.argEncryption != "none":
        for passphrase, warned in [("\u00e911 chars ok", False), ("\u00e910 chars!!", True)]:
            assert len(passphrase) == (11 if warned else 12)
            bucseTests.removeRepo()
            path = "tmp/test26_pass_%d" % bucseTests.pid
            with open(path, "w", encoding="utf-8") as f:
                f.write(passphrase + "\n")
            try:
                code, out = init(bucseTests.initArgs() + ["-P", path, repo])
            finally:
                os.remove(path)
            assert code == 0, out
            assert ("shorter than 12 characters" in out) == warned, (passphrase, out)

    # the same repository again: it already exists
    code, out = init(bucseTests.initArgs()
        + bucseTests.passphraseArgs() + [repo])
    assert code != 0, out
finally:
    bucseTests.removeRepo()
