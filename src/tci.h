/*
 * tci.h - TCI 2.1 text commands: parsing and small helpers
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TCID_TCI_H
#define TCID_TCI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TCI_MAX_ARGS 8
#define TCI_MAX_CMD  1024

/* One command. `argc` counts the arguments that are not empty: the spec
 * (4.7, note 1) has empty arguments discarded. */
struct tci_cmd
{
    char *name;                 /* lower case, trimmed */
    int argc;
    char *argv[TCI_MAX_ARGS];
    char buf[TCI_MAX_CMD];
};

enum tci_parse
{
    TCI_END,                    /* no complete command left */
    TCI_OK,
    TCI_BAD                     /* skipped: too long, or no name */
};

/* Reads the next `;`-terminated command and moves *pos past it. */
enum tci_parse tci_next(const char **pos, struct tci_cmd *cmd);

/* A logical argument is true if it is "true" or "1" in any case; anything
 * else is false (4.7, note 3). A missing argument is false. */
bool tci_arg_bool(const struct tci_cmd *cmd, int i);

/* False when the argument is missing or is not a number, which turns a set
 * request into a read request (4.7, note 2). */
bool tci_arg_int(const struct tci_cmd *cmd, int i, int64_t *value);

/* Puts back the characters CW text can't carry: ^ is :, ~ is , and * is ; */
void tci_cw_unescape(char *text);

/* Copies `in` without the characters TCI reserves (: , ;) or control
 * characters. */
void tci_clean(char *out, size_t size, const char *in);

#endif
