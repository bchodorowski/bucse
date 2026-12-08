#include <stddef.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include "conf.h"
#include "log.h"

static char* verbosityLabels[] = {
	"error", "warning", "note", "debug", "verbose_debug"};

// NULL: stdout
static FILE* logFile = NULL;

int logPrintf(int verbosity, char* format, ...)
{
	if (verbosity > conf.verbose) {
		return 0;
	}
	FILE* out = logFile != NULL ? logFile : stdout;

	// one line at a time, also from several threads
	flockfile(out);
	fprintf(out, "[%s]: ", verbosityLabels[verbosity]);

	va_list ptr;

	va_start(ptr, format);
	int result = vfprintf(out, format, ptr);
	va_end(ptr);

	fflush(out);
	funlockfile(out);
	return result;
}

int logOpenFile(const char* path)
{
	// 0600: the log holds file names
	int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
	if (fd < 0) {
		logPrintf(LOG_ERROR, "can't open the log file %s: %s\n", path, strerror(errno));
		return 1;
	}
	FILE* file = fdopen(fd, "a");
	if (file == NULL) {
		logPrintf(LOG_ERROR, "fdopen() of the log file %s: %s\n", path, strerror(errno));
		close(fd);
		return 2;
	}
	logFile = file;
	return 0;
}

void logCloseFile()
{
	if (logFile != NULL) {
		fclose(logFile);
		logFile = NULL;
	}
}
