/*
 * txlock.h - who is transmitting, on which radio, for which client
 *
 * One radio transmits at a time. An unkey is never refused.
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TCID_TXLOCK_H
#define TCID_TXLOCK_H

#include <stdbool.h>

enum tx_phase
{
    TX_FREE,
    TX_KEYING,                  /* asked of the radio, not confirmed */
    TX_ON,
    TX_UNKEYING
};

enum tx_kind
{
    TX_PTT,
    TX_TUNE,                    /* a steady carrier */
    TX_CW                       /* text the radio's own keyer is sending */
};

struct txlock
{
    enum tx_phase phase;
    enum tx_kind kind;
    unsigned client;            /* 0 = nobody */
    int radio;
};

void txlock_init(struct txlock *l);

/* May `client` key `radio`? `on_air` says that some radio is transmitting
 * already: with the lock free, that is the operator, and is left alone. */
bool txlock_key(struct txlock *l, unsigned client, int radio,
                enum tx_kind kind, bool on_air);

/* An unkey has been asked of `radio`, by anyone. */
void txlock_unkey(struct txlock *l, int radio);

/* What the radio did. */
void txlock_keyed(struct txlock *l, int radio, bool ok);
void txlock_unkeyed(struct txlock *l, int radio);
/* The radio reports it stopped by itself. */
void txlock_radio_off(struct txlock *l, int radio);

/* The client to watch while it is transmitting, or 0. */
unsigned txlock_owner(const struct txlock *l);

#endif
