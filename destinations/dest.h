/*
 * destinations/dest.h
 *
 * Destination is a polymorphic representation of where the repository is.
 * A destination is identified by the 'repository' string on init(). Also, the
 * prefix of this string denotes a type (implementation) of the destination.
 *
 * Implementations:
 * - A directory elsewhere in a filesystem.
 *   implemented in: destinations/dest_local.c,
 *   repository prefix: file://
 * - A directory accessed via ssh (sftp).
 *   implemented in: destinations/dest_ssh.c,
 *   repository prefix: ssh://
 *
 * How new action files are found is shared, see actionFiles.h.
 */

// needs <stddef.h>, <stdint.h>

#define MAX_FILEPATH_LEN 1024

#define MAX_ACTION_LEN (1024 * 1024)
#define MAX_ACTION_NAME_LEN 64

// Returns 0 if the action file was accepted, non-zero if it was rejected as a
// whole (e.g. it cannot be decrypted or parsed, possibly because it is not
// completely uploaded yet). A rejected file is read again on the next tick.
typedef int (*ActionAddedCallback)(char* actionName, char* buf, size_t size);
typedef void (*FlushActionsAddedCallback)();

// declared here, so that this header needs no include; for statfs
struct statvfs;

// returned by statfs when the destination can't tell its free space
#define DEST_STATFS_UNKNOWN 1

// returned by checkRepository when there is no repository.json
#define DEST_NO_REPOSITORY 1

typedef struct {
	int (*init)(char* repository);
	int (*postInit)();
	void (*shutdown)();
	int (*createDirs)();
	// Whether repository.json exists (it isn't read): 0, DEST_NO_REPOSITORY,
	// or another non-zero value if that can't be told.
	int (*checkRepository)();
	int (*putStorageFile)(const char* filename, char *buf, size_t size);
	int (*getStorageFile)(const char* filename, char *buf, size_t *size);
	// blocksConnection: what getConnectionId() returned before the blocks
	// the action uses were written, or 0 if it uses no new blocks. The
	// action is refused if the destination reconnected since then, as the
	// blocks may have been lost.
	int (*addActionFile)(char* filename, char *buf, size_t size,
		uint64_t blocksConnection);
	int (*putRepositoryJsonFile)(char *buf, size_t size);
	int (*getRepositoryJsonFile)(char *buf, size_t *size);
	int (*putRepositoryFile)(char *buf, size_t size);
	int (*getRepositoryFile)(char *buf, size_t *size);
	int (*setCallbackActionAdded)(ActionAddedCallback callback);
	int (*setCallbackFlushActionsAdded)(FlushActionsAddedCallback callback);
	int (*isTickable)();
	// Called about once a second, to find new action files (see
	// actionFiles.h).
	int (*tick)();
	// Fills the space of the filesystem the repository is on. Returns 0,
	// DEST_STATFS_UNKNOWN, or another non-zero value on error.
	int (*statfs)(struct statvfs* stbuf);
	// Returns a number (not 0) that changes whenever the destination
	// reconnects. NULL if it never does.
	uint64_t (*getConnectionId)();
} Destination;

// auxiliary function that returns 20 random bytes as a hex string. filename
// needs to point to a buffer of size at least 41 bytes, preferably
// MAX_ACTION_NAME_LEN bytes.
int getRandomStorageFileName(char* filename);

void getDestinationByPathPrefix(Destination** destPtr,
	char** realPathPtr,
	char* path);
