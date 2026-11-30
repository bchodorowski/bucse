// needs <stdint.h>

// the current time in microseconds since the epoch (the unit of action times)
int64_t getCurrentTime();

// the current time in nanoseconds since the epoch (the unit of atime and mtime)
int64_t getCurrentTimeNs();

// converts microseconds (e.g. an action time) to nanoseconds; a time out of
// the range of int64_t nanoseconds (years 1677 to 2262) is clamped to it
int64_t microsecondsToNanoseconds(int64_t t);

// parses a UTC time in the ISO 8601 format YYYY-MM-DDTHH:MM:SS[.ffffff]Z
// (e.g. the output of date -u +%Y-%m-%dT%H:%M:%SZ) into microseconds since
// the epoch; returns non-zero if str isn't one
int parseUtcTime(const char* str, int64_t* t);
