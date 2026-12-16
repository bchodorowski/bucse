#define PACKAGE_VERSION "0.2.1-current"

struct bucse_config {
	char *repository;
	int verbose;
	char *passphrase;
	char *passphraseFile;
	char *repositoryRealPath;
	int readOnly;
	int checkInterval;
	int fullCheckInterval;
	int noWatch;
	// refuse new files named *:Zone.Identifier
	int noZoneIdentifier;
	// the time of a historic snapshot (see parseUtcTime()), or NULL
	char *snapshot;
	// bucse-mount -e: the encryption the repository must use, NULL for aes-gcm
	char *encryption;
	// bucse-mount -o log_file: log there instead of stdout, or NULL
	char *logFile;
	// -o ssh_identity: the private key for ssh://, or NULL for the ssh agent
	// and the default keys
	char *sshIdentity;
	// -o ssh_known_hosts: the only known_hosts file for ssh://, or NULL for
	// ~/.ssh/known_hosts (and asking about an unknown host)
	char *sshKnownHosts;
	// -o space_reserve: what statfs reports as used beyond the destination's
	// usage, e.g. "2%+256M", or NULL for nothing (see parseSpaceReserve())
	char *spaceReserve;
	// bucse-init --ssh-no-ask: an unknown ssh host fails instead of being
	// asked about
	int sshNoAsk;
	// bucse-init --scrypt-n: the scrypt cost of a new aes-gcm repository, 0
	// for the default
	long scryptN;
};

extern struct bucse_config conf;

// needs <stddef.h> (size_t)

void confInit();
void confCleanup();

int confIsReadOnly();

void wipeMemory(void *p, size_t n);
