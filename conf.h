#define PACKAGE_VERSION "0.1.1-current"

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
	// the time of a historic snapshot (see parseUtcTime()), or NULL
	char *snapshot;
};

extern struct bucse_config conf;

// needs <stddef.h> (size_t)

void confInit();
void confCleanup();

int confIsReadOnly();

void wipeMemory(void *p, size_t n);
