/*
 * destinations/actionFiles.c
 *
 * Finding and reading new action files, shared by the destinations. See
 * actionFiles.h.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <inttypes.h>
#include <string.h>
#include <pthread.h>

#include "../conf.h"
#include "../log.h"

#include "dest.h"
#include "actionFiles.h"

int addActionName(ActionNames* names, const char* name)
{
	if (names->len == names->size) {
		int64_t newSize = names->size == 0 ? 16 : names->size * 2;

		char* newNames = realloc(names->names, newSize * MAX_ACTION_NAME_LEN);
		if (newNames == NULL) {
			logPrintf(LOG_ERROR, "addActionName: realloc(): %s\n", strerror(errno));
			return 1;
		}
		names->names = newNames;
		names->size = newSize;
	}

	snprintf(names->names + (MAX_ACTION_NAME_LEN * names->len), MAX_ACTION_NAME_LEN, "%s", name);
	names->len++;

	return 0;
}

void freeActionNames(ActionNames* names)
{
	free(names->names);
	names->names = NULL;
	names->len = names->size = 0;
}

char* getActionName(ActionNames* names, int64_t index)
{
	return names->names + (MAX_ACTION_NAME_LEN * index);
}

int64_t findActionName(ActionNames* names, const char* name)
{
	// TODO: consider keeping handled names sorted and searching with binary search
	for (int64_t i = 0; i < names->len; i++) {
		if (strncmp(getActionName(names, i), name, MAX_ACTION_NAME_LEN) == 0) {
			return i;
		}
	}
	return -1;
}

void removeActionName(ActionNames* names, int64_t index)
{
	names->len--;
	if (index != names->len) {
		memcpy(getActionName(names, index), getActionName(names, names->len), MAX_ACTION_NAME_LEN);
	}
}

static ActionAddedCallback cachedActionAddedCallback;
static FlushActionsAddedCallback cachedFlushActionsAddedCallback;
static pthread_mutex_t* treeMutex;

// files accepted, or written by this client (in any thread)
static ActionNames handledActions;
static pthread_mutex_t handledMutex = PTHREAD_MUTEX_INITIALIZER;
// files rejected or not readable, read again every conf.checkInterval seconds
static ActionNames rejectedActions;

// whether the watch works
static int watching;
// ticks until the next listing of the actions directory, and until rejected
// files are read again (a listing reads them too)
static int ticksToListing;
static int ticksToRetry;

int actionFilesSetCallbackActionAdded(ActionAddedCallback callback)
{
	cachedActionAddedCallback = callback;
	return 0;
}

int actionFilesSetCallbackFlushActionsAdded(FlushActionsAddedCallback callback)
{
	cachedFlushActionsAddedCallback = callback;
	return 0;
}

void actionFilesSetTreeMutex(pthread_mutex_t* mutex)
{
	treeMutex = mutex;
}

static void lockTree()
{
	if (treeMutex) {
		pthread_mutex_lock(treeMutex);
	}
}

static void unlockTree()
{
	if (treeMutex) {
		pthread_mutex_unlock(treeMutex);
	}
}

void actionFilesMarkHandled(const char* name)
{
	pthread_mutex_lock(&handledMutex);
	// if it can't be remembered, the file is read again, and its actions
	// are dropped as duplicates
	if (addActionName(&handledActions, name) != 0) {
		logPrintf(LOG_WARNING, "out of memory, action file %s will be read again\n", name);
	}
	pthread_mutex_unlock(&handledMutex);
}

static int isHandled(const char* name)
{
	pthread_mutex_lock(&handledMutex);
	int handled = findActionName(&handledActions, name) != -1;
	pthread_mutex_unlock(&handledMutex);
	return handled;
}

// The next listing comes within conf.checkInterval seconds: for a file that
// couldn't be remembered (out of memory), or after a failed listing.
static void listSoon()
{
	if (ticksToListing > conf.checkInterval) {
		ticksToListing = conf.checkInterval;
	}
}

static void rememberRejected(const char* name)
{
	if (findActionName(&rejectedActions, name) != -1) {
		return;
	}
	if (addActionName(&rejectedActions, name) != 0) {
		logPrintf(LOG_WARNING, "out of memory, action file %s will be read on the next listing\n", name);
		listSoon();
	}
}

static void forgetRejected(const char* name)
{
	int64_t index = findActionName(&rejectedActions, name);
	if (index != -1) {
		removeActionName(&rejectedActions, index);
	}
}

// Reads an action file and passes it to the callback. Returns 1 if the
// callback was called.
static int handleActionFile(ActionFileSource* source, const char* nameToHandle)
{
	// a copy: nameToHandle may point into rejectedActions, which changes
	// here (and the callback takes a char*)
	char name[MAX_ACTION_NAME_LEN];
	snprintf(name, MAX_ACTION_NAME_LEN, "%s", nameToHandle);

	if (isHandled(name)) {
		return 0;
	}

	logPrintf(LOG_VERBOSE_DEBUG, "handle new action: %s\n", name);

	char* buf = NULL;
	size_t size = 0;
	int res = source->readActionFile(name, &buf, &size);
	if (res == ACTION_FILE_MISSING) {
		// removed since it was listed or reported, e.g. packed into a
		// tar file by bucse-archive
		logPrintf(LOG_DEBUG, "action file %s removed, skipped\n", name);
		forgetRejected(name);
		return 0;
	}
	if (res != 0) {
		logPrintf(LOG_WARNING, "action file %s can't be read, it will be read again\n", name);
		rememberRejected(name);
		return 0;
	}

	if (cachedActionAddedCallback == NULL) {
		logPrintf(LOG_ERROR, "handleActionFile: no action added callback\n");
		free(buf);
		return 0;
	}

	lockTree();
	// checked again: this client may have written it meanwhile (it marks
	// the file handled with the tree mutex held)
	if (isHandled(name)) {
		unlockTree();
		free(buf);
		forgetRejected(name);
		return 0;
	}
	// marked as handled only if accepted; a rejected file (e.g. not
	// completely uploaded yet) is read again later
	int accepted = cachedActionAddedCallback(name, buf, size) == 0;
	if (accepted) {
		actionFilesMarkHandled(name);
	}
	unlockTree();
	free(buf);

	if (accepted) {
		forgetRejected(name);
	} else {
		logPrintf(LOG_WARNING, "action file %s rejected, it will be read again\n", name);
		rememberRejected(name);
	}
	return 1;
}

int actionFilesTick(ActionFileSource* source)
{
	ActionNames newActions;
	memset(&newActions, 0, sizeof(newActions));

	if (watching) {
		int res = source->pollWatch(&newActions);
		if (res == WATCH_LIST) {
			logPrintf(LOG_DEBUG, "the watch may have missed action files, listing\n");
			ticksToListing = 0;
		} else if (res == WATCH_FAILED) {
			logPrintf(LOG_WARNING, "watching for new action files failed, listing "
				"them every %d seconds instead\n", conf.checkInterval);
			source->stopWatch();
			watching = 0;
			ticksToListing = 0;
		}
	}

	if (!watching && source->watchAgain != NULL && source->watchAgain()) {
		if (source->startWatch() == 0) {
			logPrintf(LOG_NOTE, "watching for new action files again\n");
			watching = 1;
		} else {
			logPrintf(LOG_WARNING, "can't watch for new action files again, listing "
				"them every %d seconds instead\n", conf.checkInterval);
		}
		// for the files missed meanwhile
		ticksToListing = 0;
	}

	int listing = --ticksToListing <= 0;
	int retrying = --ticksToRetry <= 0;
	if (listing) {
		ticksToListing = watching ? conf.fullCheckInterval : conf.checkInterval;
		if (source->listActionFiles(&newActions) != 0) {
			logPrintf(LOG_WARNING, "listing action files failed\n");
			listSoon();
		}
	}
	if (listing || retrying) {
		ticksToRetry = conf.checkInterval;
	}

	logPrintf(LOG_DEBUG, "new actions count: %" PRId64 "\n", newActions.len);

	int flushNeeded = 0;
	for (int64_t i = 0; i < newActions.len; i++) {
		flushNeeded |= handleActionFile(source, getActionName(&newActions, i));
	}
	freeActionNames(&newActions);

	// a listing has read the rejected files already
	if (retrying && !listing) {
		// from the last one: handleActionFile() removes an accepted or
		// removed file (the last one, already handled, takes its place),
		// and adds none, since they're all there already
		for (int64_t i = rejectedActions.len - 1; i >= 0; i--) {
			flushNeeded |= handleActionFile(source, getActionName(&rejectedActions, i));
		}
	}

	// applied once, after all the files are added, so that they are sorted
	// together; meanwhile the operations can run
	if (flushNeeded) {
		if (cachedFlushActionsAddedCallback) {
			lockTree();
			cachedFlushActionsAddedCallback();
			unlockTree();
		} else {
			logPrintf(LOG_ERROR, "actionFilesTick: no flush actions added callback\n");
		}
	}

	return 0;
}

int actionFilesPostInit(ActionFileSource* source)
{
	// started before the first listing, so that a file written meanwhile
	// is either listed or reported
	if (conf.noWatch) {
		logPrintf(LOG_NOTE, "not watching for new action files (no_watch), listing "
			"them every %d seconds\n", conf.checkInterval);
	} else if (source->startWatch == NULL) {
		logPrintf(LOG_NOTE, "this destination can't watch for new action files, "
			"listing them every %d seconds\n", conf.checkInterval);
	} else if (source->startWatch() != 0) {
		logPrintf(LOG_WARNING, "can't watch for new action files, listing them "
			"every %d seconds instead\n", conf.checkInterval);
	} else {
		logPrintf(LOG_DEBUG, "watching for new action files, listing them every "
			"%d seconds in case something was missed\n", conf.fullCheckInterval);
		watching = 1;
	}

	ticksToListing = 0;
	return actionFilesTick(source);
}

void actionFilesShutdown(ActionFileSource* source)
{
	if (watching) {
		source->stopWatch();
		watching = 0;
	}
	freeActionNames(&handledActions);
	freeActionNames(&rejectedActions);
}
