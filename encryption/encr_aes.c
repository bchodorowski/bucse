#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>

#include <openssl/evp.h>

#include "../log.h"
#include "../conf.h"

#include "encr.h"

// The older backend, kept for existing repositories: weak passphrase
// derivation and no integrity check, see aes-gcm. Compatible with
// openssl enc -aes-256-cbc -pbkdf2 -md sha1 -iter 1

// a copy of the passphrase, wiped by encrAesClose()
static char *passphrase = NULL;

// Derives the key and the IV from the passphrase and the salt, like
// openssl enc -md sha1 -iter 1 does.
static void deriveKeyIv(const char *pass, const unsigned char *salt,
	unsigned char *key, unsigned char *iv)
{
	unsigned char keyiv[64];
	PKCS5_PBKDF2_HMAC_SHA1(pass, strlen(pass),
		salt, 8, 1, sizeof(keyiv), keyiv);
	memcpy(key, keyiv, 32);
	memcpy(iv, keyiv + 32, 32);
	wipeMemory(keyiv, sizeof(keyiv));
}

static int encrAesOpen(struct json_object *repositoryJson, const char *pass)
{
	(void) repositoryJson;
	if (passphrase != NULL || pass == NULL) {
		return 1;
	}
	passphrase = strdup(pass);
	return passphrase == NULL ? 2 : 0;
}

static void encrAesClose()
{
	if (passphrase != NULL) {
		wipeMemory(passphrase, strlen(passphrase));
		free(passphrase);
		passphrase = NULL;
	}
}

static int encrAesEncrypt(EncrType type, const char *name,
	const char *inBuf, size_t inSize, char *outBuf, size_t *outSize)
{
	(void) type;
	(void) name;
	EVP_CIPHER_CTX *ctx;
	if (passphrase == NULL) {
		return 1;
	}
	unsigned char salt[8];
	// secret (derived from the passphrase): wiped before returning
	unsigned char key[32];
	unsigned char iv[32];
	int result = 0;

	if (!(ctx = EVP_CIPHER_CTX_new())) {
		logPrintf(LOG_ERROR, "encrAesEncrypt: EVP_CIPHER_CTX_new failed\n");
		return 1;
	}

	FILE* f = fopen("/dev/urandom", "rb");
	if (f == NULL) {
		logPrintf(LOG_ERROR, "encrAesEncrypt: fopen(): %s\n", strerror(errno));
		EVP_CIPHER_CTX_free(ctx);
		return 2;
	}

	size_t got = fread(salt, 8, 1, f);
	if (got == 0) {
		logPrintf(LOG_ERROR, "encrAesEncrypt: fread failed\n");
		fclose(f);
		EVP_CIPHER_CTX_free(ctx);
		return 3;
	}

	fclose(f);

	deriveKeyIv(passphrase, salt, key, iv);

	outBuf += 16; // make space for Salted__ header
	*outSize -= 16;

	if (EVP_EncryptInit(ctx, EVP_aes_256_cbc(), key, iv) != 1) {
		logPrintf(LOG_ERROR, "encrAesEncrypt: EVP_EncryptInit failed\n");
		result = 4;
		goto out;
	}

	EVP_CIPHER_CTX_set_key_length(ctx, EVP_MAX_KEY_LENGTH);

	if (EVP_EncryptUpdate(ctx, (unsigned char*)outBuf, (int*)outSize, (const unsigned char*)inBuf, inSize) != 1) {
		logPrintf(LOG_ERROR, "encrAesEncrypt: EVP_EncryptUpdate failed\n");
		result = 5;
		goto out;
	}

	int tmpLen = 0;

	if (!EVP_EncryptFinal(ctx, (unsigned char*)(outBuf + *outSize), &tmpLen)) {
		logPrintf(LOG_ERROR, "encrAesEncrypt: EVP_EncryptFinal failed\n");
		result = 6;
		goto out;
	}
	*outSize += tmpLen;

	memcpy(outBuf - 16, "Salted__", 8);
	memcpy(outBuf - 8, salt, 8);

	*outSize += 16;

out:
	// EVP_CIPHER_CTX_free() clears the context's own copy of the key
	EVP_CIPHER_CTX_free(ctx);
	wipeMemory(key, sizeof(key));
	wipeMemory(iv, sizeof(iv));
	return result;
}

static int encrAesDecrypt(EncrType type, const char *name,
	const char *inBuf, size_t inSize, char *outBuf, size_t *outSize)
{
	(void) type;
	(void) name;
	EVP_CIPHER_CTX *ctx;
	if (passphrase == NULL) {
		return 1;
	}
	unsigned char salt[8];
	// secret (derived from the passphrase): wiped before returning
	unsigned char key[32];
	unsigned char iv[32];
	int result = 0;

	if (!(ctx = EVP_CIPHER_CTX_new())) {
		logPrintf(LOG_ERROR, "encrAesDecrypt: EVP_CIPHER_CTX_new failed\n");
		return 1;
	}

	if (inSize >= 16 && strncmp((const char*)inBuf, "Salted__", 8) == 0) {
		memcpy(salt, &inBuf[8], 8);
		inBuf += 16;
		inSize -= 16;
	} else {
		EVP_CIPHER_CTX_free(ctx);
		return 2;
	}

	// The data comes from the untrusted server: it must fit in outBuf.
	// A single EVP_DecryptUpdate() and EVP_DecryptFinal() together never
	// write more than inSize bytes (the padding is removed).
	if (inSize > *outSize || inSize > INT_MAX) {
		logPrintf(LOG_ERROR, "encrAesDecrypt: encrypted data too large for the buffer\n");
		EVP_CIPHER_CTX_free(ctx);
		return 6;
	}

	deriveKeyIv(passphrase, salt, key, iv);

	if (EVP_DecryptInit(ctx, EVP_aes_256_cbc(), key, iv) != 1) {
		logPrintf(LOG_ERROR, "encrAesDecrypt: EVP_DecryptInit failed\n");
		result = 3;
		goto out;
	}

	EVP_CIPHER_CTX_set_key_length(ctx, EVP_MAX_KEY_LENGTH);

	int updateLen = 0;
	if (EVP_DecryptUpdate(ctx, (unsigned char*)outBuf, &updateLen, (const unsigned char*)inBuf, (int)inSize) != 1) {
		logPrintf(LOG_ERROR, "encrAesDecrypt: EVP_DecryptUpdate failed\n");
		result = 4;
		goto out;
	}

	int tmpLen = 0;

	if (!EVP_DecryptFinal(ctx, (unsigned  char*)(outBuf + updateLen), &tmpLen)) {
		logPrintf(LOG_ERROR, "encrAesDecrypt: EVP_DecryptFinal failed\n");
		result = 5;
		goto out;
	}
	*outSize = (size_t)updateLen + tmpLen;

out:
	// EVP_CIPHER_CTX_free() clears the context's own copy of the key
	EVP_CIPHER_CTX_free(ctx);
	wipeMemory(key, sizeof(key));
	wipeMemory(iv, sizeof(iv));
	return result;
}

static int encrAesNeedsPassphrase()
{
	return 1;
}

Encryption encryptionAes = {
	.create = encrAesOpen,
	.open = encrAesOpen,
	.close = encrAesClose,
	.encrypt = encrAesEncrypt,
	.decrypt = encrAesDecrypt,
	.needsPassphrase = encrAesNeedsPassphrase
};

