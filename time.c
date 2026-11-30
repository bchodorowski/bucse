#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/time.h>
#include <stdint.h>
#include <time.h>

#include "time.h"

int64_t getCurrentTime()
{
	struct timeval tv;
	gettimeofday(&tv, NULL);

	return (int64_t)tv.tv_sec*1000000 + (int64_t)tv.tv_usec;
}

int64_t getCurrentTimeNs()
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);

	return microsecondsToNanoseconds((int64_t)ts.tv_sec*1000000) + ts.tv_nsec;
}

int64_t microsecondsToNanoseconds(int64_t t)
{
	if (t > INT64_MAX / 1000) {
		return INT64_MAX;
	}
	if (t < INT64_MIN / 1000) {
		return INT64_MIN;
	}
	return t * 1000;
}

// days since 1970-01-01 of a date in the proleptic Gregorian calendar
// (Howard Hinnant's days_from_civil; timegm() isn't C99)
static int64_t daysFromCivil(int64_t y, int m, int d)
{
	y -= m <= 2;
	int64_t era = (y >= 0 ? y : y - 399) / 400;
	int64_t yoe = y - era * 400;
	int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + doe - 719468;
}

static int isDigit(char c)
{
	return c >= '0' && c <= '9';
}

// parses exactly n digits
static int parseDigits(const char** s, int n, int* value)
{
	*value = 0;
	for (int i = 0; i < n; i++) {
		if (!isDigit(**s)) {
			return 1;
		}
		*value = *value * 10 + (**s - '0');
		(*s)++;
	}
	return 0;
}

int parseUtcTime(const char* str, int64_t* t)
{
	static const int daysInMonth[] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
	const char* s = str;
	int year, month, day, hour, minute, second;

	if (parseDigits(&s, 4, &year) || *s++ != '-'
			|| parseDigits(&s, 2, &month) || *s++ != '-'
			|| parseDigits(&s, 2, &day) || *s++ != 'T'
			|| parseDigits(&s, 2, &hour) || *s++ != ':'
			|| parseDigits(&s, 2, &minute) || *s++ != ':'
			|| parseDigits(&s, 2, &second)) {
		return 1;
	}
	// a fraction of a second, up to microseconds (the unit of action times)
	int64_t microseconds = 0;
	if (*s == '.') {
		s++;
		int digits = 0;
		while (isDigit(*s)) {
			if (digits == 6) {
				return 1;
			}
			microseconds = microseconds * 10 + (*s - '0');
			digits++;
			s++;
		}
		if (digits == 0) {
			return 1;
		}
		for (; digits < 6; digits++) {
			microseconds *= 10;
		}
	}
	if (*s++ != 'Z' || *s != '\0') {
		return 1;
	}

	int leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
	if (month < 1 || month > 12 || day < 1 || day > daysInMonth[month - 1]
			|| (month == 2 && day == 29 && !leap)
			|| hour > 23 || minute > 59 || second > 59) {
		return 1;
	}

	int64_t seconds = daysFromCivil(year, month, day) * 86400
		+ hour * 3600 + minute * 60 + second;
	*t = seconds * 1000000 + microseconds;
	return 0;
}
