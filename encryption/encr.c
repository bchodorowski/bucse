#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "../log.h"

#include "encr.h"

extern Encryption encryptionNone;
extern Encryption encryptionAes;
extern Encryption encryptionAesGcm;

size_t getMaxEncryptedBlockSize(size_t blockSize)
{
	blockSize *= 2;
	if (blockSize < 256) {
		blockSize = 256;
	}
	return blockSize;
}

Encryption* getEncryptionByName(const char* name)
{
	if (strcmp(name, "none") == 0) {
		return &encryptionNone;
	} else if (strcmp(name, "aes") == 0) {
		return &encryptionAes;
	} else if (strcmp(name, "aes-gcm") == 0) {
		return &encryptionAesGcm;
	} else {
		logPrintf(LOG_ERROR, "Unsupported encryption: %s\n", name);
		return NULL;
	}
}
