#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "conf.h"

struct bucse_config conf;

void confInit()
{
	memset(&conf, 0, sizeof(conf));
	conf.verbose = 2;
	conf.readOnly = 0;
	conf.checkInterval = 10;
	conf.fullCheckInterval = 300;
	conf.noWatch = 0;
	conf.noZoneIdentifier = 0;
}

void confCleanup()
{
	if (conf.repository) {
		free(conf.repository);
		conf.repository = NULL;
	}
	if (conf.repositoryRealPath) {
		free(conf.repositoryRealPath);
		conf.repositoryRealPath = NULL;
	}
	if (conf.passphrase) {
		wipeMemory(conf.passphrase, strlen(conf.passphrase));
		free(conf.passphrase);
		conf.passphrase = NULL;
	}
	if (conf.passphraseFile) {
		free(conf.passphraseFile);
		conf.passphraseFile = NULL;
	}
	if (conf.snapshot) {
		free(conf.snapshot);
		conf.snapshot = NULL;
	}
	if (conf.encryption) {
		free(conf.encryption);
		conf.encryption = NULL;
	}
	if (conf.logFile) {
		free(conf.logFile);
		conf.logFile = NULL;
	}
	if (conf.sshIdentity) {
		free(conf.sshIdentity);
		conf.sshIdentity = NULL;
	}
	if (conf.sshKnownHosts) {
		free(conf.sshKnownHosts);
		conf.sshKnownHosts = NULL;
	}
	if (conf.spaceReserve) {
		free(conf.spaceReserve);
		conf.spaceReserve = NULL;
	}
}

int confIsReadOnly()
{
	// a historic snapshot can't be changed
	return conf.readOnly || conf.snapshot != NULL;
}

// Overwrites a secret with zeros. A memset() of a buffer that is never read
// again can be optimised away; writes through a volatile pointer can't.
// (explicit_bzero() would do the same, but it isn't C99.)
void wipeMemory(void *p, size_t n)
{
	volatile unsigned char *v = p;
	while (n > 0) {
		*v++ = 0;
		n--;
	}
}
