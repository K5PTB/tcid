/*
 * util.h - time and logging
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TCID_UTIL_H
#define TCID_UTIL_H

#include <stdint.h>

/* Milliseconds on a clock that never jumps. */
int64_t now_ms(void);

enum log_level
{
    LOG_ERROR,
    LOG_INFO,
    LOG_DEBUG
};

extern enum log_level log_threshold;

void log_msg(enum log_level level, const char *fmt, ...)
#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
;

#endif
