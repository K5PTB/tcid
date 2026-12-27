/*
 * cw.h - CW text as TCI sends it
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TCID_CW_H
#define TCID_CW_H

#include <stddef.h>
#include <stdint.h>

#include "tci.h"

/* CW_MACROS text ready for the radio's keyer. The speed marks < and > and
 * the bars around abbreviations are removed: Hamlib's keyers can't change
 * speed inside a text or join letters. */
void cw_macro_text(char *out, size_t size, const char *arg);

/* CW_MSG: prefix, callsign (CALL$2 sends it twice) and suffix, joined with
 * single spaces. An empty string if it has too few parts. */
void cw_msg_text(char *out, size_t size, const struct tci_cmd *cmd);

/* How long the text takes at `wpm`. */
int64_t cw_duration_ms(const char *text, int wpm);

#endif
