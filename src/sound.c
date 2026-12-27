/*
 * sound.c - one radio's sound devices, usually its USB sound card
 *
 * The devices' own threads only copy samples in and out under a short lock.
 * Finding, opening and closing them can take long, so it has a thread too.
 *
 * tcid never uses the system's default device: that is the microphone and
 * the speakers of the computer.
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "sound.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "miniaudio.h"

#include "resample.h"
#include "util.h"

#define PERIOD_MS       10
#define RX_MAX          SOUND_RATE              /* a second */
#define TX_MAX          (2 * SOUND_RATE)
#define TX_LATE_MAX     (SOUND_RATE * 6 / 10)   /* what a late start may add */
#define RETRY_MS        2000
#define SILENT_MS       2000    /* a device this quiet is gone */
#define TONE_HZ         1500.0  /* as AetherSDR's tune tone */
#define TONE_LEVEL      0.5
#define TONE_RAMP       (TONE_LEVEL / (SOUND_RATE / 200))       /* 5 ms */
#define DUMMY_HZ        1000.0
#define DUMMY_LEVEL     0.1
#define TWO_PI          6.28318530717958647693
#define NAMES_MAX       64

enum tx_mode
{
    TX_SILENT,
    TX_AUDIO,
    TX_TONE
};

struct half
{
    const char *what;
    char name[256];             /* as in the settings; "" = not wanted */
    bool is_dummy;
    ma_device_type type;
    ma_device device;
    bool is_open;               /* the opener thread's */
    char problem[512];          /* the last one reported */
    int64_t retry_at;

    /* Under the lock */
    bool working;
    bool stopped;
    int64_t heard_at;           /* the device's last sign of life */
};

struct sound
{
    struct half in;
    struct half out;
    void (*notify)(void *);
    void *notify_arg;
    pthread_t thread;
    bool started;
    double dummy_phase;

    pthread_mutex_t lock;
    bool stopping;
    bool listening;
    float rx[RX_MAX];
    int rx_at;
    int rx_len;

    enum tx_mode mode;
    float tx[TX_MAX];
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

/* Tried in this order. On Linux, sound cards are opened directly: no other
 * program's sounds can get in. PulseAudio (or PipeWire) is for devices that
 * exist only there, such as AetherSDR's DAX devices. */
static const ma_backend backends[] =
{
#if defined(__APPLE__)
    ma_backend_coreaudio
#elif defined(_WIN32)
    ma_backend_wasapi
#else
    ma_backend_alsa, ma_backend_pulseaudio
#endif
};

#define N_BACKENDS ((int)(sizeof(backends) / sizeof(backends[0])))

static bool context_ready[N_BACKENDS];
static ma_context contexts[N_BACKENDS];
static pthread_mutex_t contexts_lock = PTHREAD_MUTEX_INITIALIZER;

static ma_context *context_for(int i)
{
    /* Kept for good: a program needs one of each at most. */
    if (!context_ready[i])
    {
        ma_context_config cfg = ma_context_config_init();

        cfg.pulse.pApplicationName = "tcid";
        context_ready[i] = ma_context_init(&backends[i], 1, &cfg, &contexts[i])
                           == MA_SUCCESS;
    }

    return context_ready[i] ? &contexts[i] : NULL;
}

/* ---- the devices' threads ---- */

static void took_in(struct sound *s, const float *in, int n, int stride)
{
    bool tell;
    int i;

    pthread_mutex_lock(&s->lock);
    s->in.heard_at = now_ms();

    for (i = 0; s->listening && i < n; i++)
    {
        s->rx[(s->rx_at + s->rx_len) % RX_MAX] = in[i * stride];

        if (s->rx_len < RX_MAX)
        {
            s->rx_len++;
        }
        else
        {
            s->rx_at = (s->rx_at + 1) % RX_MAX;
        }
    }

    tell = s->listening;
    pthread_mutex_unlock(&s->lock);

    if (tell)
    {
        s->notify(s->notify_arg);
    }
}

static float next_tone(struct sound *s, bool on)
{
    float x;

    s->tone_level += on ? TONE_RAMP : -TONE_RAMP;
    s->tone_level = s->tone_level > TONE_LEVEL ? TONE_LEVEL
                    : s->tone_level < 0.0 ? 0.0 : s->tone_level;
    x = (float)(s->tone_level * sin(s->tone_phase));
    s->tone_phase = fmod(s->tone_phase + TWO_PI * TONE_HZ / SOUND_RATE, TWO_PI);
    return x;
}

static float next_audio(struct sound *s)
{
    float x;

    if (!s->running)
    {
        return 0.0f;
    }

    if (!s->tx_len)
    {
        s->gap++;
        return 0.0f;
    }

    x = s->tx[s->tx_at];
    s->tx_at = (s->tx_at + 1) % TX_MAX;
    s->tx_len--;
    s->sent++;
    return x;
}

static void put_out(struct sound *s, float *out, int n)
{
    bool tell;
    int i;

    pthread_mutex_lock(&s->lock);
    s->out.heard_at = now_ms();

    if (s->mode == TX_AUDIO && !s->running && s->tx_len
            && (s->tx_len >= s->prefill
                || s->played - s->written_at >= s->prefill))
    {
        s->running = true;
    }

    for (i = 0; i < n; i++)
    {
        float x = 0.0f;

        if (s->mode == TX_TONE || s->tone_level > 0.0)
        {
            x = next_tone(s, s->mode == TX_TONE);
        }

        if (s->mode == TX_AUDIO)
        {
            x += next_audio(s);
        }

        if (fabsf(x) > s->peak)
        {
            s->peak = fabsf(x);
        }

        out[2 * i] = out[2 * i + 1] = x;
    }

    if (s->mode != TX_SILENT)
    {
        s->played += n;
    }

    tell = s->mode == TX_AUDIO;
    pthread_mutex_unlock(&s->lock);

    if (tell)
    {
        s->notify(s->notify_arg);
    }
}

static void on_data(ma_device *device, void *out, const void *in,
                    ma_uint32 frames)
{
    struct sound *s = device->pUserData;

    if (device->type == ma_device_type_capture)
    {
        /* The left channel: a radio with two receivers has the main one
         * there, and all others have the same on both. */
        took_in(s, in, (int) frames, 2);
    }
    else
    {
        put_out(s, out, (int) frames);
    }
}

static void on_change(const ma_device_notification *what)
{
    struct sound *s = what->pDevice->pUserData;
    struct half *h = what->pDevice->type == ma_device_type_capture ? &s->in
                     : &s->out;

    if (what->type == ma_device_notification_type_stopped)
    {
        pthread_mutex_lock(&s->lock);
        h->stopped = true;
        pthread_mutex_unlock(&s->lock);
    }
}

/* ---- finding and opening them ---- */

int sound_match(const char *wanted, const char *const names[], int n)
{
    size_t len = strlen(wanted);
    int found = -1;
    int i;
    int pass;

    for (pass = 0; len && pass < 2; pass++)
    {
        for (i = 0; i < n; i++)
        {
            const char *at = names[i];
            bool hit = pass == 0 && strcasecmp(at, wanted) == 0;

            for (; pass == 1 && !hit && *at; at++)
            {
                hit = strncasecmp(at, wanted, len) == 0;
            }

            if (hit)
            {
                if (found >= 0)
                {
                    return -2;
                }

                found = i;
            }
        }

        if (found >= 0)
        {
            break;
        }
    }

    return found;
}

struct found
{
    int n;
    ma_device_id id[NAMES_MAX];
    char text[NAMES_MAX][256];
    const char *name[NAMES_MAX];
};

/* The devices of one kind. */
static void find_devices(ma_context *context, ma_device_type type,
                         struct found *f)
{
    ma_device_info *play;
    ma_device_info *capture;
    ma_device_info *list;
    ma_uint32 n_play;
    ma_uint32 n_capture;
    ma_uint32 n;
    ma_uint32 i;

    f->n = 0;

    if (ma_context_get_devices(context, &play, &n_play, &capture, &n_capture)
            != MA_SUCCESS)
    {
        return;
    }

    list = type == ma_device_type_capture ? capture : play;
    n = type == ma_device_type_capture ? n_capture : n_play;

    for (i = 0; i < n && f->n < NAMES_MAX; i++)
    {
        char *text = f->text[f->n];

        if (context->backend != ma_backend_alsa)
        {
            snprintf(text, sizeof(f->text[0]), "%s", list[i].name);
        }
        else if (list[i].id.alsa[0] == ':')
        {
            /* Two cards of one kind differ only in their number. */
            snprintf(text, sizeof(f->text[0]), "%s [%s]", list[i].name,
                     list[i].id.alsa + 1);
        }
        else
        {
            /* Not a sound card, but a way to the system's default device. */
            continue;
        }

        f->id[f->n] = list[i].id;

        if (context->backend == ma_backend_alsa)
        {
            /* The card itself, with none of ALSA's sharing on top. */
            snprintf(f->id[f->n].alsa, sizeof(f->id[f->n].alsa), "hw%s",
                     list[i].id.alsa);
        }

        f->name[f->n++] = text;
    }
}

static void explain(struct half *h, const char *problem)
{
    if (strcmp(h->problem, problem) != 0)
    {
        snprintf(h->problem, sizeof(h->problem), "%s", problem);
        log_msg(LOG_ERROR, "sound: %s; will keep trying", problem);
    }
}

static bool open_on(struct sound *s, struct half *h, ma_context *context,
                    bool *found_it)
{
    static struct found f;      /* large; contexts_lock is held */
    ma_device_config cfg = ma_device_config_init(h->type);
    char problem[512];
    ma_result rc;
    int i;

    find_devices(context, h->type, &f);
    i = sound_match(h->name, f.name, f.n);

    if (i == -1)
    {
        return false;
    }

    *found_it = true;

    if (i == -2)
    {
        snprintf(problem, sizeof(problem), "more than one device to %s has "
                 "\"%s\" in its name (see --list-audio)", h->what, h->name);
        explain(h, problem);
        return false;
    }

    cfg.sampleRate = SOUND_RATE;
    cfg.periodSizeInMilliseconds = PERIOD_MS;
    cfg.periods = 3;
    cfg.dataCallback = on_data;
    cfg.notificationCallback = on_change;
    cfg.pUserData = s;
    cfg.wasapi.noAutoStreamRouting = MA_TRUE;
    cfg.capture.pDeviceID = cfg.playback.pDeviceID = &f.id[i];
    cfg.capture.format = cfg.playback.format = ma_format_f32;
    cfg.capture.channels = cfg.playback.channels = 2;
    cfg.capture.shareMode = cfg.playback.shareMode =
                                context->backend == ma_backend_alsa
                                ? ma_share_mode_exclusive
                                : ma_share_mode_shared;

    pthread_mutex_lock(&s->lock);
    h->stopped = false;
    h->heard_at = now_ms();
    pthread_mutex_unlock(&s->lock);
    rc = ma_device_init(context, &cfg, &h->device);

    if (rc == MA_SUCCESS)
    {
        rc = ma_device_start(&h->device);

        if (rc != MA_SUCCESS)
        {
            ma_device_uninit(&h->device);
        }
    }

    if (rc != MA_SUCCESS)
    {
        snprintf(problem, sizeof(problem), "can't %s \"%s\": %s", h->what,
                 f.name[i], rc == MA_BUSY ? "another program is using it"
                 : ma_result_description(rc));
        explain(h, problem);
        return false;
    }

    log_msg(LOG_INFO, "sound: ready to %s \"%s\"", h->what, f.name[i]);
    return true;
}

static void try_half(struct sound *s, struct half *h)
{
    char problem[512];
    bool found_it = false;
    int i;

    if (h->is_dummy)
    {
        h->is_open = true;
        log_msg(LOG_INFO, "sound: ready to %s a simulated device", h->what);
    }
    else
    {
        pthread_mutex_lock(&contexts_lock);

        for (i = 0; i < N_BACKENDS && !h->is_open && !found_it; i++)
        {
            ma_context *context = context_for(i);

            h->is_open = context && open_on(s, h, context, &found_it);
        }

        pthread_mutex_unlock(&contexts_lock);

        if (!h->is_open && !found_it)
        {
            snprintf(problem, sizeof(problem), "found no device to %s with "
                     "\"%s\" in its name (see --list-audio)", h->what,
                     h->name);
            explain(h, problem);
        }
    }

    if (h->is_open)
    {
        h->problem[0] = '\0';
        pthread_mutex_lock(&s->lock);
        h->working = true;
        pthread_mutex_unlock(&s->lock);
    }
}

static void close_half(struct sound *s, struct half *h)
{
    pthread_mutex_lock(&s->lock);
    h->working = false;
    pthread_mutex_unlock(&s->lock);

    if (h->is_open && !h->is_dummy)
    {
        ma_device_uninit(&h->device);
    }

    h->is_open = false;
}

static void look_after(struct sound *s, struct half *h)
{
    int64_t now = now_ms();
    bool gone;

    if (!h->name[0])
    {
        return;
    }

    if (h->is_open)
    {
        pthread_mutex_lock(&s->lock);
        gone = !h->is_dummy && (h->stopped || now - h->heard_at > SILENT_MS);
        pthread_mutex_unlock(&s->lock);

        if (gone)
        {
            log_msg(LOG_ERROR, "sound: the device to %s is gone; will keep "
                    "trying", h->what);
            close_half(s, h);
            h->retry_at = now + RETRY_MS;
        }
    }
    else if (now >= h->retry_at)
    {
        try_half(s, h);
        h->retry_at = now_ms() + RETRY_MS;
    }
}

static void run_dummies(struct sound *s, int n)
{
    float buf[2 * SOUND_RATE / 10];
    int i;

    n = n > SOUND_RATE / 10 ? SOUND_RATE / 10 : n;

    if (s->in.is_dummy && s->in.is_open)
    {
        for (i = 0; i < n; i++)
        {
            buf[i] = (float)(DUMMY_LEVEL * sin(s->dummy_phase));
            s->dummy_phase = fmod(s->dummy_phase
                                  + TWO_PI * DUMMY_HZ / SOUND_RATE, TWO_PI);
        }

        took_in(s, buf, n, 1);
    }

    if (s->out.is_dummy && s->out.is_open)
    {
        put_out(s, buf, n);
    }
}

static void *sound_thread(void *arg)
{
    struct sound *s = arg;
    struct timespec pause = { 0, PERIOD_MS * 1000000 };
    int64_t before = now_ms();

    pthread_mutex_lock(&s->lock);

    while (!s->stopping)
    {
        int64_t now;

        pthread_mutex_unlock(&s->lock);
        look_after(s, &s->in);
        look_after(s, &s->out);
        now = now_ms();
        run_dummies(s, (int)(now - before) * (SOUND_RATE / 1000));
        before = now;
        nanosleep(&pause, NULL);
        pthread_mutex_lock(&s->lock);
    }

    pthread_mutex_unlock(&s->lock);
    close_half(s, &s->in);
    close_half(s, &s->out);
    return NULL;
}

/* ---- the interface ---- */

static void set_up(struct half *h, const char *what, const char *name,
                   ma_device_type type)
{
    h->what = what;
    h->type = type;
    snprintf(h->name, sizeof(h->name), "%s", name);
    h->is_dummy = strcasecmp(name, SOUND_DUMMY) == 0;
}

struct sound *sound_create(const char *in, const char *out,
                           void (*notify)(void *), void *arg)
{
    struct sound *s = calloc(1, sizeof(*s));

    if (!s)
    {
        return NULL;
    }

    s->notify = notify;
    s->notify_arg = arg;
    set_up(&s->in, "receive from", in, ma_device_type_capture);
    set_up(&s->out, "transmit to", out, ma_device_type_playback);
    pthread_mutex_init(&s->lock, NULL);
    s->started = pthread_create(&s->thread, NULL, sound_thread, s) == 0;

    if (!s->started)
    {
        sound_destroy(s);
        return NULL;
    }

    return s;
}

void sound_destroy(struct sound *s)
{
    if (!s)
    {
        return;
    }

    if (s->started)
    {
        pthread_mutex_lock(&s->lock);
        s->stopping = true;
        pthread_mutex_unlock(&s->lock);
        pthread_join(s->thread, NULL);
    }

    pthread_mutex_destroy(&s->lock);
    free(s);
}

bool sound_can_send(struct sound *s)
{
    bool ok;

    pthread_mutex_lock(&s->lock);
    ok = s->out.working && !s->out.stopped
         && now_ms() - s->out.heard_at < SILENT_MS / 2;
    pthread_mutex_unlock(&s->lock);
    return ok;
}

void sound_listen(struct sound *s, bool on)
{
    pthread_mutex_lock(&s->lock);

    if (s->listening != on)
    {
        s->listening = on;
        s->rx_len = 0;
    }

    pthread_mutex_unlock(&s->lock);
}

int sound_read(void *ctx, float *out, int max)
{
    struct sound *s = ctx;
    int n;
    int i;

    pthread_mutex_lock(&s->lock);
    n = s->rx_len < max ? s->rx_len : max;

    for (i = 0; i < n; i++)
    {
        out[i] = s->rx[(s->rx_at + i) % RX_MAX];
    }

    s->rx_at = (s->rx_at + n) % RX_MAX;
    s->rx_len -= n;
    pthread_mutex_unlock(&s->lock);
    return n;
}

void sound_tx_start(void *ctx, bool tone, int prefill)
{
    struct sound *s = ctx;

    pthread_mutex_lock(&s->lock);
    s->mode = tone ? TX_TONE : TX_AUDIO;
    s->prefill = prefill;
    s->running = false;
    s->tx_len = 0;
    s->written_at = -1;
    s->played = s->sent = s->gap = s->missing = 0;
    s->peak = 0.0f;
    pthread_mutex_unlock(&s->lock);
}

void sound_tx_stop(void *ctx)
{
    struct sound *s = ctx;
    enum tx_mode mode;
    int64_t played;
    int64_t sent;
    int64_t missing;
    float peak;

    pthread_mutex_lock(&s->lock);
    mode = s->mode;
    played = s->played;
    sent = s->sent;
    missing = s->missing;
    peak = s->peak;
    s->mode = TX_SILENT;
    s->tx_len = 0;
    pthread_mutex_unlock(&s->lock);

    if (mode == TX_SILENT)
    {
        return;
    }

    log_msg(LOG_INFO, "sound: sent %.2f s of %s, peak %.1f dB, %lld ms missing",
            (double)(mode == TX_TONE ? played : sent) / SOUND_RATE,
            mode == TX_TONE ? "tone" : "audio",
            peak > 0.0f ? 20.0 * log10(peak) : -99.0,
            (long long)(missing / (SOUND_RATE / 1000)));
}

void sound_write(void *ctx, const float *in, int n)
{
    struct sound *s = ctx;
    int limit;
    int i;

    pthread_mutex_lock(&s->lock);

    if (s->mode == TX_AUDIO && n > 0)
    {
        limit = s->prefill + TX_LATE_MAX;
        limit = limit > TX_MAX ? TX_MAX : limit;
        s->missing += s->gap;
        s->gap = 0;

        if (s->written_at < 0)
        {
            s->written_at = s->played;
        }

        for (i = 0; i < n; i++)
        {
            if (s->tx_len == limit)
            {
                /* Better a gap than being on the air ever later. */
                s->tx_at = (s->tx_at + 1) % TX_MAX;
                s->tx_len--;
                s->missing++;
            }

            s->tx[(s->tx_at + s->tx_len++) % TX_MAX] = in[i];
        }
    }

    pthread_mutex_unlock(&s->lock);
}

int64_t sound_played(void *ctx)
{
    struct sound *s = ctx;
    int64_t played;

    pthread_mutex_lock(&s->lock);
    played = s->played;
    pthread_mutex_unlock(&s->lock);
    return played;
}

void sound_list(FILE *to)
{
    static struct found f;
    int i;
    int k;
    int kind;

    pthread_mutex_lock(&contexts_lock);

    for (i = 0; i < N_BACKENDS; i++)
    {
        ma_context *context = context_for(i);

        if (!context)
        {
            continue;
        }

        for (kind = 0; kind < 2; kind++)
        {
            fprintf(to, "%s, %s:\n", ma_get_backend_name(backends[i]),
                    kind ? "output, for audio_out" : "input, for audio_in");
            find_devices(context, kind ? ma_device_type_playback
                         : ma_device_type_capture, &f);

            for (k = 0; k < f.n; k++)
            {
                fprintf(to, "  %s\n", f.name[k]);
            }
        }
    }

    pthread_mutex_unlock(&contexts_lock);
}
