// needs <stddef.h> (size_t)

// We need a bit larger buffer for decryption due to how EVP_DecryptUpdate() works.
// Quote from https://www.openssl.org/docs/man1.1.1/man3/EVP_DecryptUpdate.html
//
// > The parameters and restrictions are identical to the encryption operations
// > except that if padding is enabled the decrypted data buffer out passed to
// > EVP_DecryptUpdate() should have sufficient room for (inl +
// > cipher_block_size) bytes unless the cipher block size is 1 in which case inl
// > bytes is sufficient.
#define DECRYPTED_BUFFER_MARGIN 16

// returned by open() when the passphrase doesn't match the repository
#define ENCR_WRONG_PASSPHRASE 100

// json-c's json_object
struct json_object;

// What is encrypted: aes-gcm binds it to the ciphertext, so that e.g. a
// block can't be passed off as an action file or as another block.
typedef enum {
	EncrRepository,
	EncrAction,
	EncrBlock
} EncrType;

typedef struct {
	// bucse-init: creates the keys, adds what the backend needs to
	// repository.json and opens the backend
	int (*create)(struct json_object *repositoryJson, const char *passphrase);
	// bucse-mount: derives the keys from repository.json and the passphrase
	int (*open)(struct json_object *repositoryJson, const char *passphrase);
	// name: the storage file name for EncrBlock, otherwise NULL
	int (*encrypt)(EncrType type, const char *name,
		const char *inBuf, size_t inSize, char *outBuf, size_t *outSize);
	int (*decrypt)(EncrType type, const char *name,
		const char *inBuf, size_t inSize, char *outBuf, size_t *outSize);
	// mlock()s the keys (open() and create() do it too); bucse-mount
	// calls it again after fuse_daemonize(), since fork() doesn't keep it
	void (*lock)();
	// wipes the keys
	void (*close)();

	int (*needsPassphrase)();
} Encryption;

size_t getMaxEncryptedBlockSize(size_t blockSize);

Encryption* getEncryptionByName(const char* name);
