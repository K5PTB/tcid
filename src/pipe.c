/*
 * pipe.c - samples on their way between a radio's sound and the clients
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "pipe.h"

#include <math.h>
#include <string.h>

#include "util.h"

#define CLIP_LEVEL      0.985f
#define CLIP_COUNT      (SOUND_RATE / 1000)     /* in a second */
#define CLIP_AGAIN_MS   60000
#define ZEROS_MAX       (10 * SOUND_RATE)
#define ZEROS_AGAIN_MS  600000
#define TX_LATE_MAX     (SOUND_RATE * 6 / 10)   /* what a late start may add */
#define TONE_HZ         1500.0  /* as AetherSDR's tune tone */
#define TONE_LEVEL      0.5
#define TONE_RAMP       (TONE_LEVEL / (SOUND_RATE / 200))       /* 5 ms */
#define TWO_PI          6.28318530717958647693

void pipe_init(struct pipe *p, void (*notify)(void *), void *arg)
{
    memset(p, 0, sizeof(*p));
    p->notify = notify;
    p->notify_arg = arg;
    pthread_mutex_init(&p->lock, NULL);
}

void pipe_destroy(struct pipe *p)
{
    pthread_mutex_destroy(&p->lock);
}

/* ---- the carrier's side ---- */

/* With the lock held. True once in a while if the audio is distorted. */
static bool clips(struct pipe *p, float x)
{
    int64_t now;
    bool much;

    p->clipped += fabsf(x) >= CLIP_LEVEL;

    if (++p->judged < SOUND_RATE)
    {
        return false;
    }

    much = p->clipped > CLIP_COUNT;
    p->judged = p->clipped = 0;
    now = now_ms();

    if (!much || (p->warned_at && now - p->warned_at < CLIP_AGAIN_MS))
    {
        return false;
    }

    p->warned_at = now;
    return true;
}

/* With the lock held. True if there has been nothing for a while: not even the
 * noise that every sound input has. Once for each silence, and not often: a
 * closed squelch can look the same. */
static bool is_dead(struct pipe *p, float x)
{
    int64_t now;

    if (x != 0.0f)
    {
        p->zeros = 0;
        return false;
    }

    if (p->zeros >= ZEROS_MAX || ++p->zeros < ZEROS_MAX)
    {
        return false;
    }

    now = now_ms();

    if (p->silence_told_at && now - p->silence_told_at < ZEROS_AGAIN_MS)
    {
        return false;
    }

    p->silence_told_at = now;
    return true;
}

void pipe_put(struct pipe *p, const float *in, int n, int stride)
{
    bool warn = false;
    bool dead = false;
    bool tell;
    int i;

    pthread_mutex_lock(&p->lock);

    for (i = 0; p->listening && i < n; i++)
    {
        p->rx[(p->rx_at + p->rx_len) % PIPE_RX_MAX] = in[i * stride];
        warn |= clips(p, in[i * stride]);
        dead |= is_dead(p, in[i * stride]);

        if (p->rx_len < PIPE_RX_MAX)
        {
            p->rx_len++;
        }
        else
        {
            p->rx_at = (p->rx_at + 1) % PIPE_RX_MAX;
        }
    }

    tell = p->listening;
    pthread_mutex_unlock(&p->lock);

    if (warn)
    {
        log_msg(LOG_ERROR, "sound: the audio from the radio is too loud and "
                "distorted. Turn down the sound device's input level, and its "
                "automatic gain off");
    }

    if (dead)
    {
        log_msg(LOG_ERROR, "sound: the audio from the radio has been completely "
                "silent for 10 seconds. "
#ifdef __APPLE__
                "macOS does that to a program that may not use the microphone: "
                "look in System Settings, Privacy & Security, Microphone, for "
                "the app that started tcid. "
#endif
                "It can also be a closed squelch, or the wrong sound device");
    }

    if (tell)
    {
        p->notify(p->notify_arg);
    }
}

static float next_tone(struct pipe *p, bool on)
{
    float x;

    p->tone_level += on ? TONE_RAMP : -TONE_RAMP;
    p->tone_level = p->tone_level > TONE_LEVEL ? TONE_LEVEL
                    : p->tone_level < 0.0 ? 0.0 : p->tone_level;
    x = (float)(p->tone_level * sin(p->tone_phase));
    p->tone_phase = fmod(p->tone_phase + TWO_PI * TONE_HZ / SOUND_RATE, TWO_PI);
    return x;
}

static float next_audio(struct pipe *p)
{
    float x;

    if (!p->running)
    {
        return 0.0f;
    }

    if (!p->tx_len)
    {
        p->gap++;
        return 0.0f;
    }

    x = p->tx[p->tx_at];
    p->tx_at = (p->tx_at + 1) % PIPE_TX_MAX;
    p->tx_len--;
    p->sent++;
    return x;
}

void pipe_take(struct pipe *p, float *out, int n)
{
    bool tell;
    int i;

    pthread_mutex_lock(&p->lock);

    if (p->mode == PIPE_AUDIO && !p->running && p->tx_len
            && (p->tx_len >= p->prefill
                || p->played - p->written_at >= p->prefill))
    {
        p->running = true;
    }

    for (i = 0; i < n; i++)
    {
        float x = 0.0f;

        if (p->mode == PIPE_TONE || p->tone_level > 0.0)
        {
            x = next_tone(p, p->mode == PIPE_TONE);
        }

        if (p->mode == PIPE_AUDIO)
        {
            x += next_audio(p);
        }

        if (fabsf(x) > p->peak)
        {
            p->peak = fabsf(x);
        }

        out[i] = x;
    }

    if (p->mode != PIPE_SILENT)
    {
        p->played += n;
    }

    tell = p->mode == PIPE_AUDIO;
    pthread_mutex_unlock(&p->lock);

    if (tell)
    {
        p->notify(p->notify_arg);
    }
}

bool pipe_active(struct pipe *p)
{
    bool active;

    pthread_mutex_lock(&p->lock);
    active = p->mode != PIPE_SILENT || p->tone_level > 0.0;
    pthread_mutex_unlock(&p->lock);
    return active;
}

/* ---- the server's side ---- */

void pipe_listen(struct pipe *p, bool on)
{
    pthread_mutex_lock(&p->lock);

    if (p->listening != on)
    {
        p->listening = on;
        p->rx_len = 0;
    }

    pthread_mutex_unlock(&p->lock);
}

int pipe_read(void *ctx, float *out, int max)
{
    struct pipe *p = ctx;
    int n;
    int i;

    pthread_mutex_lock(&p->lock);
    n = p->rx_len < max ? p->rx_len : max;

    for (i = 0; i < n; i++)
    {
        out[i] = p->rx[(p->rx_at + i) % PIPE_RX_MAX];
    }

    p->rx_at = (p->rx_at + n) % PIPE_RX_MAX;
    p->rx_len -= n;
    pthread_mutex_unlock(&p->lock);
    return n;
}

void pipe_tx_start(void *ctx, bool tone, int prefill)
{
    struct pipe *p = ctx;

    pthread_mutex_lock(&p->lock);
    p->mode = tone ? PIPE_TONE : PIPE_AUDIO;
    p->prefill = prefill;
    p->running = false;
    p->tx_len = 0;
    p->written_at = -1;
    p->played = p->sent = p->gap = p->missing = 0;
    p->peak = 0.0f;
    pthread_mutex_unlock(&p->lock);
}

void pipe_tx_stop(void *ctx)
{
    struct pipe *p = ctx;
    enum pipe_mode mode;
    int64_t played;
    int64_t sent;
    int64_t missing;
    float peak;

    pthread_mutex_lock(&p->lock);
    mode = p->mode;
    played = p->played;
    sent = p->sent;
    missing = p->missing;
    peak = p->peak;
    p->mode = PIPE_SILENT;
    p->tx_len = 0;
    pthread_mutex_unlock(&p->lock);

    if (mode == PIPE_SILENT)
    {
        return;
    }

    log_msg(LOG_INFO, "sound: sent %.2f s of %s, peak %.1f dB, %lld ms missing",
            (double)(mode == PIPE_TONE ? played : sent) / SOUND_RATE,
            mode == PIPE_TONE ? "tone" : "audio",
            peak > 0.0f ? 20.0 * log10(peak) : -99.0,
            (long long)(missing / (SOUND_RATE / 1000)));
}

void pipe_write(void *ctx, const float *in, int n)
{
    struct pipe *p = ctx;
    int limit;
    int i;

    pthread_mutex_lock(&p->lock);

    if (p->mode == PIPE_AUDIO && n > 0)
    {
        limit = p->prefill + TX_LATE_MAX;
        limit = limit > PIPE_TX_MAX ? PIPE_TX_MAX : limit;
        p->missing += p->gap;
        p->gap = 0;

        if (p->written_at < 0)
        {
            p->written_at = p->played;
        }

        for (i = 0; i < n; i++)
        {
            if (p->tx_len == limit)
            {
                /* Better a gap than being on the air ever later. */
                p->tx_at = (p->tx_at + 1) % PIPE_TX_MAX;
                p->tx_len--;
                p->missing++;
            }

            p->tx[(p->tx_at + p->tx_len++) % PIPE_TX_MAX] = in[i];
        }
    }

    pthread_mutex_unlock(&p->lock);
}

int64_t pipe_played(void *ctx)
{
    struct pipe *p = ctx;
    int64_t played;

    pthread_mutex_lock(&p->lock);
    played = p->played;
    pthread_mutex_unlock(&p->lock);
    return played;
}
