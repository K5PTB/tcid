/*
 * check.h - the tests' only tool
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TCID_CHECK_H
#define TCID_CHECK_H

#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(x)                                                        \
    do                                                                  \
    {                                                                   \
        if (!(x))                                                       \
        {                                                               \
            printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #x);      \
            failures++;                                                 \
        }                                                               \
    } while (0)

#define CHECK_STR(a, b)                                                 \
    do                                                                  \
    {                                                                   \
        const char *a_ = (a);                                           \
        const char *b_ = (b);                                           \
                                                                        \
        if (strcmp(a_, b_) != 0)                                        \
        {                                                               \
            printf("%s:%d: \"%s\" is not \"%s\"\n", __FILE__, __LINE__, \
                   a_, b_);                                             \
            failures++;                                                 \
        }                                                               \
    } while (0)

#define DONE() (printf("%s\n", failures ? "FAILED" : "ok"), failures != 0)

#endif
