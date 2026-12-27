/*
 * util.c - time and logging
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "util.h"

#include <stdarg.h>
#include <stdio.h>
#include <time.h>

enum log_level log_threshold = LOG_INFO;

int64_t now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void log_msg(enum log_level level, const char *fmt, ...)
{
    char line[512];
    char stamp[16];
    time_t t;
    struct tm *tm;
    va_list ap;

    if (level > log_threshold)
    {
        return;
    }

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);

    t = time(NULL);
    tm = localtime(&t);
    strftime(stamp, sizeof(stamp), "%H:%M:%S", tm);
    fprintf(stderr, "%s %s%s\n", stamp, level == LOG_ERROR ? "error: " : "",
            line);
    fflush(stderr);
}
