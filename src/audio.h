/*
 * audio.h - the audio streams between clients and the radios' sound devices
 *
 * No sockets and no sound devices in here: both are reached through
 * functions it is given. All of it runs on the server's thread.
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TCID_AUDIO_H
#define TCID_AUDIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "config.h"
#include "resample.h"
#include "stream.h"

#define AUDIO_CLIENTS        32
#define TX_BUFFER_MIN_MS     50
#define TX_BUFFER_MAX_MS     500

enum tx_source
{
    TXS_RADIO,                  /* the radio's own: microphone or keyer */
    TXS_CLIENT,                 /* a client's audio stream */
    TXS_TONE                    /* tcid's own steady tone */
};

/* One radio's sound, always 48 kHz mono. */
struct audio_device
{
    void *ctx;                  /* NULL = this radio has none */
    int (*read)(void *ctx, float *out, int max);
    /* Starts sending to the radio: a tone, or what write() brings, once
     * `prefill` samples of it are there. */
    void (*tx_start)(void *ctx, bool tone, int prefill);
    void (*tx_stop)(void *ctx);         /* at once; the rest is dropped */
    void (*write)(void *ctx, const float *in, int n);
    int64_t (*played)(void *ctx);       /* samples since tx_start() */
};

struct audio_rx
{
    bool on;
    struct resampler down;
    float block[STREAM_SAMPLES_MAX];
    int filled;
    uint32_t count;
};

struct audio_client
{
    unsigned id;                /* 0 = free */
    int rate;
    enum sample_format format;
    int channels;
    int samples;                /* 0 = the default for the rate */
    int buffer_ms;
    struct audio_rx rx[MAX_RADIOS];
};

struct audio
{
    struct audio_device device[MAX_RADIOS];
    void (*send)(void *arg, unsigned client, const unsigned char *frame,
                 size_t len);
    void *send_arg;
    struct audio_client client[AUDIO_CLIENTS];
    bool paused[MAX_RADIOS];

    /* The transmission in progress */
    enum tx_source source;      /* TXS_RADIO = none that needs tcid */
    unsigned tx_client;
    int tx_radio;
    int64_t asked;              /* 48 kHz samples asked of the client */
    uint32_t chrono_count;
    struct resampler up;
    int up_rate;
};

void audio_init(struct audio *a,
                void (*send)(void *arg, unsigned client,
                             const unsigned char *frame, size_t len),
                void *send_arg);
void audio_connect(struct audio *a, unsigned client);
void audio_disconnect(struct audio *a, unsigned client);
struct audio_client *audio_find(struct audio *a, unsigned client);

/* A client's settings. Each keeps what it had if the value won't do. */
void audio_set_rate(struct audio_client *c, int64_t rate);
void audio_set_format(struct audio_client *c, const char *name);
void audio_set_channels(struct audio_client *c, int64_t channels);
void audio_set_samples(struct audio_client *c, int64_t samples);
void audio_set_buffering(struct audio_client *c, int64_t ms);
int audio_samples(const struct audio_client *c);

void audio_rx_enable(struct audio_client *c, int radio, bool on);
bool audio_wanted(const struct audio *a, int radio);

/* Receive audio stops while the radio transmits. */
void audio_pause(struct audio *a, int radio, bool paused);
/* What is on the air now. Call it with every change; repeating it does
 * nothing. */
void audio_transmit(struct audio *a, enum tx_source source, unsigned client,
                    int radio);
void audio_binary(struct audio *a, unsigned client, const unsigned char *data,
                  size_t len);
/* Moves whatever is waiting. Call it whenever a device has done something. */
void audio_pump(struct audio *a);

#endif
