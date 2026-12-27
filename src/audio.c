/*
 * audio.c - the audio streams between clients and the radios' sound devices
 *
 * Section numbers refer to the TCI Protocol 2.1 specification.
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "audio.h"

#include <string.h>

#define CHUNK        480        /* 10 ms */
#define MS(ms)       ((ms) * (SOUND_RATE / 1000))

void audio_init(struct audio *a,
                void (*send)(void *arg, unsigned client,
                             const unsigned char *frame, size_t len),
                void *send_arg)
{
    memset(a, 0, sizeof(*a));
    a->send = send;
    a->send_arg = send_arg;
}

struct audio_client *audio_find(struct audio *a, unsigned client)
{
    int i;

    for (i = 0; client && i < AUDIO_CLIENTS; i++)
    {
        if (a->client[i].id == client)
        {
            return &a->client[i];
        }
    }

    return NULL;
}

void audio_connect(struct audio *a, unsigned client)
{
    int i;

    for (i = 0; i < AUDIO_CLIENTS; i++)
    {
        struct audio_client *c = &a->client[i];

        if (!c->id)
        {
            memset(c, 0, sizeof(*c));
            c->id = client;
            c->rate = SOUND_RATE;
            c->format = SAMPLE_FLOAT32;
            c->channels = 2;
            c->buffer_ms = TX_BUFFER_MIN_MS;
            return;
        }
    }
}

void audio_disconnect(struct audio *a, unsigned client)
{
    struct audio_client *c = audio_find(a, client);

    if (c)
    {
        c->id = 0;
    }
}

/* ---- settings ---- */

/* Whatever was half collected had the old format. */
static void restart(struct audio_client *c)
{
    int r;

    for (r = 0; r < MAX_RADIOS; r++)
    {
        c->rx[r].filled = 0;
        resample_init(&c->rx[r].down, SOUND_RATE, c->rate);
    }
}

void audio_set_rate(struct audio_client *c, int64_t rate)
{
    if (rate != c->rate && (rate == 8000 || rate == 12000 || rate == 24000
                            || rate == 48000))
    {
        c->rate = (int) rate;
        restart(c);
    }
}

void audio_set_format(struct audio_client *c, const char *name)
{
    sample_format_find(name, &c->format);
}

void audio_set_channels(struct audio_client *c, int64_t channels)
{
    c->channels = channels < 1 ? 1 : channels > 2 ? 2 : (int) channels;
}

void audio_set_samples(struct audio_client *c, int64_t samples)
{
    c->samples = samples < STREAM_SAMPLES_MIN ? STREAM_SAMPLES_MIN
                 : samples > STREAM_SAMPLES_MAX ? STREAM_SAMPLES_MAX
                 : (int) samples;
}

void audio_set_buffering(struct audio_client *c, int64_t ms)
{
    c->buffer_ms = ms < TX_BUFFER_MIN_MS ? TX_BUFFER_MIN_MS
                   : ms > TX_BUFFER_MAX_MS ? TX_BUFFER_MAX_MS : (int) ms;
}

int audio_samples(const struct audio_client *c)
{
    if (c->samples)
    {
        return c->samples;
    }

    return c->rate == 48000 ? 2048 : c->rate == 24000 ? 1024
           : c->rate == 12000 ? 512 : 256;
}

/* Samples of one channel in a packet. */
static int packet_frames(const struct audio_client *c)
{
    return audio_samples(c) / c->channels;
}

/* ---- receiving ---- */

void audio_rx_enable(struct audio_client *c, int radio, bool on)
{
    struct audio_rx *rx = &c->rx[radio];

    if (on && !rx->on)
    {
        rx->filled = 0;
        rx->count = 0;
        resample_init(&rx->down, SOUND_RATE, c->rate);
    }

    rx->on = on;
}

bool audio_wanted(const struct audio *a, int radio)
{
    int i;

    for (i = 0; i < AUDIO_CLIENTS; i++)
    {
        if (a->client[i].id && a->client[i].rx[radio].on)
        {
            return true;
        }
    }

    return false;
}

void audio_pause(struct audio *a, int radio, bool paused)
{
    int i;

    if (a->paused[radio] == paused)
    {
        return;
    }

    a->paused[radio] = paused;

    for (i = 0; i < AUDIO_CLIENTS; i++)
    {
        struct audio_rx *rx = &a->client[i].rx[radio];

        rx->filled = 0;
        rx->count = 0;          /* starts over between RX and TX (3.4) */

        if (rx->on)
        {
            resample_init(&rx->down, SOUND_RATE, a->client[i].rate);
        }
    }
}

static void send_block(struct audio *a, struct audio_client *c, int radio,
                       int frames)
{
    struct audio_rx *rx = &c->rx[radio];
    unsigned char frame[STREAM_FRAME_MAX];
    unsigned char *to = frame + STREAM_HEADER;
    int size = sample_size(c->format);
    struct stream_header h =
    {
        .receiver = (uint32_t) radio,
        .rate = (uint32_t) c->rate,
        .format = c->format,
        .length = (uint32_t)(frames * c->channels),
        .type = STREAM_RX_AUDIO,
        .channels = (uint32_t) c->channels,
        .count = rx->count++,
    };
    int i;
    int k;

    stream_put_header(frame, &h);

    for (i = 0; i < frames; i++)
    {
        for (k = 0; k < c->channels; k++)
        {
            sample_put(to, c->format, rx->block[i]);
            to += size;
        }
    }

    a->send(a->send_arg, c->id, frame, (size_t)(to - frame));
}

static void feed(struct audio *a, struct audio_client *c, int radio,
                 const float *in, int n)
{
    struct audio_rx *rx = &c->rx[radio];
    float low[CHUNK + 1];
    int made = resample(&rx->down, in, n, low);
    int frames = packet_frames(c);
    int i;

    for (i = 0; i < made; i++)
    {
        rx->block[rx->filled++] = low[i];

        /* Not ==: the client may just have asked for smaller packets. */
        if (rx->filled >= frames)
        {
            send_block(a, c, radio, frames);
            rx->filled = 0;
        }
    }
}

/* ---- transmitting ---- */

void audio_transmit(struct audio *a, enum tx_source source, unsigned client,
                    int radio)
{
    struct audio_device *d;

    if (source == a->source && (source == TXS_RADIO
                                || (client == a->tx_client
                                    && radio == a->tx_radio)))
    {
        return;
    }

    if (a->source != TXS_RADIO)
    {
        d = &a->device[a->tx_radio];
        d->tx_stop(d->ctx);
    }

    a->source = source;
    a->tx_client = client;
    a->tx_radio = radio;
    a->asked = 0;
    a->chrono_count = 0;
    a->up_rate = 0;

    if (source != TXS_RADIO)
    {
        struct audio_client *c = audio_find(a, client);

        d = &a->device[radio];
        d->tx_start(d->ctx, source == TXS_TONE,
                    MS(c ? c->buffer_ms : TX_BUFFER_MIN_MS));
        audio_pump(a);
    }
}

/* Asks the client for audio at the pace the sound device plays it, so that
 * the two can't drift apart. */
static void ask_for_audio(struct audio *a)
{
    struct audio_device *d = &a->device[a->tx_radio];
    struct audio_client *c = audio_find(a, a->tx_client);
    unsigned char frame[STREAM_HEADER];
    struct stream_header h;
    int64_t played;
    int packet;

    if (!c)
    {
        return;
    }

    h.receiver = (uint32_t) a->tx_radio;
    h.rate = (uint32_t) c->rate;
    h.format = c->format;
    h.channels = (uint32_t) c->channels;
    h.length = (uint32_t)(packet_frames(c) * c->channels);
    h.type = STREAM_TX_CHRONO;
    packet = packet_frames(c) * (SOUND_RATE / c->rate);
    played = d->played(d->ctx);

    while (a->asked - played < MS(c->buffer_ms) + packet)
    {
        h.count = a->chrono_count++;
        stream_put_header(frame, &h);
        a->send(a->send_arg, c->id, frame, sizeof(frame));
        a->asked += packet;
    }
}

void audio_binary(struct audio *a, unsigned client, const unsigned char *data,
                  size_t len)
{
    struct audio_device *d;
    struct stream_header h;
    const unsigned char *from = data + STREAM_HEADER;
    float low[CHUNK];
    float high[CHUNK * RESAMPLE_FACTOR];
    size_t frames;
    int size;

    if (a->source != TXS_CLIENT || client != a->tx_client
            || !stream_get_header(data, len, &h)
            || h.type != STREAM_TX_AUDIO || h.receiver != (uint32_t) a->tx_radio
            || h.format >= SAMPLE_FORMATS || h.channels > 2)
    {
        return;
    }

    if (h.channels == 0)
    {
        /* Not filled in by programs written for older versions of TCI. */
        h.channels = (uint32_t) audio_find(a, client)->channels;
    }

    if ((int64_t) h.rate != a->up_rate)
    {
        if (h.rate > SOUND_RATE
                || !resample_init(&a->up, (int) h.rate, SOUND_RATE))
        {
            a->up_rate = 0;
            return;
        }

        a->up_rate = (int) h.rate;
    }

    size = sample_size((enum sample_format) h.format);
    len = (len - STREAM_HEADER) / (size_t) size;
    frames = (h.length < len ? h.length : len) / h.channels;
    d = &a->device[a->tx_radio];

    while (frames > 0)
    {
        int n = frames < CHUNK ? (int) frames : CHUNK;
        int i;

        for (i = 0; i < n; i++)
        {
            low[i] = sample_get(from, (enum sample_format) h.format);
            from += size;

            if (h.channels == 2)
            {
                low[i] = (low[i]
                          + sample_get(from, (enum sample_format) h.format))
                         / 2.0f;
                from += size;
            }
        }

        d->write(d->ctx, high, resample(&a->up, low, n, high));
        frames -= (size_t) n;
    }
}

void audio_pump(struct audio *a)
{
    float in[CHUNK];
    int r;
    int i;
    int n;

    if (a->source == TXS_CLIENT)
    {
        ask_for_audio(a);
    }

    for (r = 0; r < MAX_RADIOS; r++)
    {
        struct audio_device *d = &a->device[r];

        while (d->ctx && (n = d->read(d->ctx, in, CHUNK)) > 0)
        {
            for (i = 0; !a->paused[r] && i < AUDIO_CLIENTS; i++)
            {
                if (a->client[i].id && a->client[i].rx[r].on)
                {
                    feed(a, &a->client[i], r, in, n);
                }
            }
        }
    }
}
