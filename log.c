#include <stddef.h>
#include <stdio.h>
#include <stdarg.h>

#include "conf.h"
#include "log.h"

static char* verbosityLabels[] = {
	"error", "warning", "note", "debug", "verbose_debug"};

int logPrintf(int verbosity, char* format, ...)
{
	if (verbosity > conf.verbose) {
		return 0;
	}

	// one line at a time, also from several threads
	flockfile(stdout);
	fprintf(stdout, "[%s]: ", verbosityLabels[verbosity]);

	va_list ptr;

	va_start(ptr, format);
	int result = vfprintf(stdout, format, ptr);
	va_end(ptr);

	fflush(stdout);
	funlockfile(stdout);
	return result;
}

