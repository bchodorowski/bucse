#!/bin/python3

# bucse-init fails (non-zero exit code) without a repository argument, with an
# option that is missing its argument (and says so), with an invalid
# --scrypt-n, and when it can't create the repository. It warns that aes is
# weak, and notes that a 'none' repository needs bucse-mount -o unencrypted.

import bucseTests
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
    if bucseTests.argEncryption == "aes":
        assert "the aes encryption is weak" in out, out
    elif bucseTests.argEncryption == "none":
        assert "needs -o unencrypted" in out, out
    else:
        assert "[warning]" not in out and "[note]" not in out, out

    # the same repository again: it already exists
    code, out = init(bucseTests.initArgs()
        + bucseTests.passphraseArgs() + [repo])
    assert code != 0, out
finally:
    bucseTests.removeRepo()
