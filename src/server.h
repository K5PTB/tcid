/*
 * server.h - the WebSocket side of tcid
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TCID_SERVER_H
#define TCID_SERVER_H

#include <stdbool.h>

#include "config.h"

/* Opens the radios and serves clients until server_stop(). False if it could
 * not start. */
bool server_run(const struct config *cfg);

/* Safe to call from a signal handler. */
void server_stop(void);

/* May a page from `origin` connect to us as `host`? Programs send no origin.
 * Browsers do, and a page from another site must not reach the radio. */
bool origin_allowed(const char *origin, const char *host, const char *allowed);

#endif
