#include <stddef.h>
#include <string.h>

#include "encr.h"

static int encrNoneOpen(struct json_object *repositoryJson, const char *passphrase)
{
	(void) repositoryJson;
	(void) passphrase;
	return 0;
}

static int encrNoneEncrypt(EncrType type, const char *name,
	const char *inBuf, size_t inSize, char *outBuf, size_t *outSize)
{
	(void) type;
	(void) name;
	if (inSize > *outSize) {
		return 1;
	}
	memcpy(outBuf, inBuf, inSize);
	*outSize = inSize;
	return 0;
}

static int encrNoneDecrypt(EncrType type, const char *name,
	const char *inBuf, size_t inSize, char *outBuf, size_t *outSize)
{
	(void) type;
	(void) name;
	// the data comes from the untrusted server: it must fit in outBuf
	if (inSize > *outSize) {
		return 1;
	}
	memcpy(outBuf, inBuf, inSize);
	*outSize = inSize;
	return 0;
}

static void encrNoneNoKeys()
{
}

static int encrNoneNeedsPassphrase()
{
	return 0;
}

Encryption encryptionNone = {
	.create = encrNoneOpen,
	.open = encrNoneOpen,
	.encrypt = encrNoneEncrypt,
	.decrypt = encrNoneDecrypt,
	.lock = encrNoneNoKeys,
	.close = encrNoneNoKeys,
	.needsPassphrase = encrNoneNeedsPassphrase
};
