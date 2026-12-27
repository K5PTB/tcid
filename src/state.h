/*
 * state.h - the last known value of everything tcid reports about a radio
 *
 * Written by the radio's thread, read by the server's.
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TCID_STATE_H
#define TCID_STATE_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

enum param
{
    P_FREQ,                     /* Hz, the receiving VFO (channel A) */
    P_FREQ_B,                   /* Hz, the other VFO (channel B) */
    P_MODE,                     /* Hamlib rmode_t */
    P_FILTER,                   /* a = low edge, b = high edge, Hz */
    P_SPLIT,
    P_RIT_ON,
    P_RIT,                      /* Hz */
    P_XIT_ON,
    P_XIT,                      /* Hz */
    P_LOCK,
    P_DRIVE,                    /* percent */
    P_AGC,                      /* enum tci_agc */
    P_NB,
    P_NR,
    P_ANF,
    P_APF,
    P_NF,                       /* manual notch */
    P_SQL,
    P_AF,                       /* percent */
    P_MUTE,
    P_MON,
    P_MON_LEVEL,                /* percent */
    P_KEYSPD,                   /* WPM */
    P_TRX,
    P_TX_ENABLE,
    /* Meters: sent to clients that ask for them, not on every change */
    P_SMETER,                   /* dBm */
    P_TX_POWER,                 /* tenths of a watt */
    P_SWR,                      /* hundredths */
    P_COUNT
};

#define P_BIT(p)       (1u << (p))
#define P_METERS       (P_BIT(P_SMETER) | P_BIT(P_TX_POWER) | P_BIT(P_SWR))

struct pval
{
    bool known;
    int64_t a;
    int64_t b;
};

struct rstate
{
    pthread_mutex_t lock;
    struct pval v[P_COUNT];
    uint32_t dirty;             /* changed since the last rstate_take_dirty() */
};

void rstate_init(struct rstate *s);
void rstate_destroy(struct rstate *s);

/* True if this changed the value. */
bool rstate_set(struct rstate *s, enum param p, int64_t a, int64_t b);
void rstate_forget(struct rstate *s, enum param p);
struct pval rstate_get(struct rstate *s, enum param p);
bool rstate_on(struct rstate *s, enum param p);     /* known and not zero */
bool rstate_is_dirty(struct rstate *s, enum param p);
uint32_t rstate_take_dirty(struct rstate *s);

#endif
