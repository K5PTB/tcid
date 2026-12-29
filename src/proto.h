/*
 * proto.h - the TCI server's behavior: what each command does and who is told
 *
 * No sockets and no calls to a radio in here: commands become requests for
 * the radio's thread, and text goes out through a callback. All of it runs
 * on the server's thread.
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TCID_PROTO_H
#define TCID_PROTO_H

#include <stdbool.h>
#include <stdint.h>

#include "audio.h"
#include "config.h"
#include "radio.h"
#include "state.h"
#include "txlock.h"

#define MAX_CLIENTS 32
#define PROTO_TEXT_MAX 4096

struct proto_radio
{
    const struct radio_info *info;
    struct rstate *state;
    bool (*submit)(void *ctx, const struct radio_req *req);
    void *ctx;
    /* Can audio be sent to its transmitter now? NULL if never. */
    bool (*sound_ready)(void *sound);
    void *sound;
    bool data_only;             /* it takes that audio in data modes only */
};

struct proto_client
{
    unsigned id;                /* 0 = free */
    bool rx_sensors;
    int rx_interval;
    int64_t rx_due;
    struct pval rx_sent[MAX_RADIOS];
    bool tx_sensors;
    int tx_interval;
    int64_t tx_due;
};

struct proto_hold
{
    unsigned client;            /* 0 = the operator, at the radio */
    int64_t until;
};

struct proto
{
    /* The receivers clients see, in order: receiver n is radio[n]. */
    int n_radios;
    struct proto_radio radio[MAX_RADIOS];
    void (*send)(void *arg, unsigned client, const char *text);
    void *send_arg;

    struct audio *audio;        /* NULL if no radio has a sound device */

    struct txlock tx;
    enum tx_source source;      /* of the transmission `tx` is about */
    int tune_drive[MAX_RADIOS]; /* percent, -1 = no client has set it */
    int tune_drive_told[MAX_RADIOS];    /* what clients heard last, or -1 */
    bool tune_told[MAX_RADIOS]; /* the same */
    int tune_limit_ms;          /* a carrier isn't on for longer */
    int64_t tune_since;         /* 0 = not tuning, or not yet noticed */
    struct proto_hold hold[MAX_RADIOS][P_COUNT];
    int64_t client_at[MAX_RADIOS];      /* when a client last set anything */
    uint32_t seen[MAX_RADIOS];          /* parameters reported before */
    struct proto_client client[MAX_CLIENTS];
    int64_t cw_until;           /* when the radio's keyer should be done */
    bool cw_empty_sent;
    int64_t tx_freq;
    char described[PROTO_TEXT_MAX];     /* the last description sent */
};

void proto_init(struct proto *p,
                void (*send)(void *arg, unsigned client, const char *text),
                void *send_arg);
void proto_add_radio(struct proto *p, const struct proto_radio *radio);

/* `client` is any number but 0. False if there are too many. */
bool proto_connect(struct proto *p, unsigned client, int64_t now);
void proto_disconnect(struct proto *p, unsigned client);
void proto_text(struct proto *p, unsigned client, const char *text,
                int64_t now);
void proto_event(struct proto *p, int radio, const struct radio_event *ev,
                 int64_t now);
/* Call every 30 ms: sends changes and meters. */
void proto_tick(struct proto *p, int64_t now);

/* Where the audio on the air has to come from, once the radio is keyed. */
enum tx_source proto_tx_source(const struct proto *p, unsigned *client,
                               int *radio);
/* Is this radio transmitting, or about to? */
bool proto_busy(const struct proto *p, int radio);

/* The client that is transmitting, or 0. */
unsigned proto_tx_client(const struct proto *p);

#endif
