/*
 * pipe.h - samples on their way between a radio's sound and the clients
 *
 * One side belongs to whatever carries the radio's sound, with a thread and
 * a pace of its own. The other side is the server's. Always 48 kHz mono.
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TCID_PIPE_H
#define TCID_PIPE_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#include "resample.h"

#define PIPE_RX_MAX     SOUND_RATE              /* a second */
#define PIPE_TX_MAX     (2 * SOUND_RATE)

enum pipe_mode
{
    PIPE_SILENT,
    PIPE_AUDIO,
    PIPE_TONE
};

struct pipe
{
    /* Called on the carrier's thread when there is something to do. */
    void (*notify)(void *);
    void *notify_arg;

    pthread_mutex_t lock;
    bool listening;
    float rx[PIPE_RX_MAX];
    int rx_at;
    int rx_len;
    int judged;                 /* samples in this second */
    int clipped;                /* of them as loud as can be */
    int64_t warned_at;          /* 0 = never */
    int zeros;                  /* samples of nothing at all in a row */
    int64_t silence_told_at;    /* 0 = never */

    enum pipe_mode mode;
    float tx[PIPE_TX_MAX];
    int tx_at;
    int tx_len;
    int prefill;
    bool running;               /* enough has come in to start */
    int64_t written_at;         /* `played` at the first write, -1 = none */
    int64_t played;
    int64_t sent;
    int64_t gap;                /* silence since the audio ran out */
    int64_t missing;            /* ... that had more audio after it */
    float peak;
    double tone_phase;
    double tone_level;
};

void pipe_init(struct pipe *p, void (*notify)(void *), void *arg);
void pipe_destroy(struct pipe *p);

/* The carrier: received samples in, every `stride`th of them; samples to
 * transmit out, silence if there are none. */
void pipe_put(struct pipe *p, const float *in, int n, int stride);
void pipe_take(struct pipe *p, float *out, int n);
/* Is there anything but silence to come? */
bool pipe_active(struct pipe *p);

/* Is received audio of any use? Without a listener there is no `notify`. */
void pipe_listen(struct pipe *p, bool on);

/* For struct audio_device; `ctx` is the struct pipe. */
int pipe_read(void *ctx, float *out, int max);
void pipe_tx_start(void *ctx, bool tone, int prefill);
void pipe_tx_stop(void *ctx);
void pipe_write(void *ctx, const float *in, int n);
int64_t pipe_played(void *ctx);

#endif
