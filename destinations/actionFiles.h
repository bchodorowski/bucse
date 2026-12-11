/*
 * destinations/actionFiles.h
 *
 * Finding and reading new action files, shared by the destinations. A
 * destination provides an ActionFileSource (how to list the actions
 * directory, read an action file, and optionally watch the directory for new
 * files); this module decides when to list, watch or retry, and remembers
 * which files were handled.
 *
 * - With a watch, new files are read as soon as the watch reports them (on
 *   the next tick), and the directory is listed only every
 *   conf.fullCheckInterval seconds, in case the watch missed something.
 * - Without one (the destination can't watch, starting the watch failed,
 *   -o no_watch, or the watch failed later), the directory is listed every
 *   conf.checkInterval seconds, until the destination asks for the watch to
 *   be started again (watchAgain(), e.g. after it reconnected).
 * - A rejected file (or one that couldn't be read) is read again every
 *   conf.checkInterval seconds, without a listing, until it is accepted or
 *   removed.
 */

// needs <stddef.h>, <stdint.h>, <pthread.h>, and dest.h (the callback types)

// A list of action file names (or other short names, e.g. of storage files),
// at most MAX_ACTION_NAME_LEN - 1 characters each.
typedef struct {
	char* names;
	int64_t len;
	int64_t size;
} ActionNames;

// Returns non-zero if out of memory.
int addActionName(ActionNames* names, const char* name);
void freeActionNames(ActionNames* names);
char* getActionName(ActionNames* names, int64_t index);
// Returns the index of name, or -1.
int64_t findActionName(ActionNames* names, const char* name);
// Removes the name at index (the last name takes its place).
void removeActionName(ActionNames* names, int64_t index);

// returned by ActionFileSource.readActionFile() when the file doesn't exist
// (any more)
#define ACTION_FILE_MISSING 1

// returned by ActionFileSource.pollWatch()
#define WATCH_OK 0       // the new files (maybe none) were added
#define WATCH_LIST 1     // events may have been lost: list the directory
#define WATCH_FAILED 2   // the watch doesn't work any more

typedef struct {
	// Adds the name of every file in the actions directory, except those
	// whose name starts with a dot. Returns 0 on success.
	int (*listActionFiles)(ActionNames* names);
	// Reads the whole action file into a new malloc()ed buffer. Returns 0
	// on success, ACTION_FILE_MISSING if the file doesn't exist, or another
	// non-zero value on another error.
	int (*readActionFile)(const char* name, char** buf, size_t* size);
	// Starts watching the actions directory for new files. Returns 0 once
	// every file completed from then on will be reported by pollWatch().
	// NULL if the destination can't watch.
	int (*startWatch)();
	// Adds the names of the files completed (written and closed, or moved
	// into the directory) since the last call, without blocking, and
	// returns WATCH_OK, WATCH_LIST or WATCH_FAILED. A name can be reported
	// more than once, and a file whose name starts with a dot doesn't have
	// to be reported.
	int (*pollWatch)(ActionNames* names);
	// Stops the watch. Called after a successful startWatch() only.
	void (*stopWatch)();
	// Returns 1 if a watch that failed should be started again (e.g. the
	// destination reconnected). NULL if never.
	int (*watchAgain)();
} ActionFileSource;

int actionFilesSetCallbackActionAdded(ActionAddedCallback callback);
// Held while the callbacks run, not while files are listed or read. NULL
// (the default): no locking.
void actionFilesSetTreeMutex(pthread_mutex_t* mutex);
int actionFilesSetCallbackFlushActionsAdded(FlushActionsAddedCallback callback);

// Starts the watch (unless conf.noWatch) and reads every action file.
int actionFilesPostInit(ActionFileSource* source);
// Called about once a second.
int actionFilesTick(ActionFileSource* source);
// Remembers an action file written by this client, so it isn't read.
void actionFilesMarkHandled(const char* name);
// Stops the watch and frees the lists.
void actionFilesShutdown(ActionFileSource* source);
