/*
 * test_audio.c - rates, sample formats, streams and device names
 *
 * No sound device is used.
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <math.h>
#include <stdlib.h>

#include "audio.h"
#include "check.h"
#include "sound.h"

#define TWO_PI   6.28318530717958647693
#define MAX_OUT  400

struct sent
{
    unsigned client;
    struct stream_header h;
    size_t len;
    unsigned char data[STREAM_FRAME_MAX];
};

static struct audio a;
static struct sent out[MAX_OUT];
static int n_out;

/* The fake device */
static float incoming[SOUND_RATE];
static int n_incoming;
static float played[4 * SOUND_RATE];
static int n_played;
static int64_t clock_played;
static int starts;
static int stops;
static bool started_tone;
static int started_prefill;

static void on_send(void *arg, unsigned client, const unsigned char *frame,
                    size_t len)
{
    struct sent *s = &out[n_out];

    (void) arg;
    CHECK(n_out < MAX_OUT);
    n_out += n_out < MAX_OUT - 1;
    s->client = client;
    s->len = len;
    CHECK(stream_get_header(frame, len, &s->h));
    memcpy(s->data, frame + STREAM_HEADER, len - STREAM_HEADER);
}

static int dev_read(void *ctx, float *to, int max)
{
    int n = n_incoming < max ? n_incoming : max;

    (void) ctx;
    memcpy(to, incoming, (size_t) n * sizeof(*to));
    n_incoming -= n;
    memmove(incoming, incoming + n, (size_t) n_incoming * sizeof(*to));
    return n;
}

static void dev_start(void *ctx, bool tone, int prefill)
{
    (void) ctx;
    starts++;
    started_tone = tone;
    started_prefill = prefill;
    clock_played = 0;
    n_played = 0;
}

static void dev_stop(void *ctx)
{
    (void) ctx;
    stops++;
}

static void dev_write(void *ctx, const float *in, int n)
{
    (void) ctx;
    CHECK(n_played + n <= 4 * SOUND_RATE);
    memcpy(played + n_played, in, (size_t) n * sizeof(*in));
    n_played += n;
}

static int64_t dev_played(void *ctx)
{
    (void) ctx;
    return clock_played;
}

static void setup(void)
{
    struct audio_device d = { &a, dev_read, dev_start, dev_stop, dev_write,
               dev_played
    };

    audio_init(&a, on_send, NULL);
    a.device[0] = d;
    audio_connect(&a, 1);
    audio_connect(&a, 2);
    n_out = n_incoming = n_played = starts = stops = 0;
    clock_played = 0;
}

/* The radio's sound device delivers a tone. */
static void receive(int n, double hz)
{
    static double phase;
    int i;

    for (i = 0; i < n; i++)
    {
        incoming[n_incoming++] = (float)(0.5 * sin(phase));
        phase = fmod(phase + TWO_PI * hz / SOUND_RATE, TWO_PI);
    }

    audio_pump(&a);
}

/* How much of one frequency is in there: 1.0 for a full-scale sine. */
static double level(const float *x, int n, double hz, double rate)
{
    double re = 0.0;
    double im = 0.0;
    int i;

    for (i = 0; i < n; i++)
    {
        re += x[i] * cos(TWO_PI * hz * i / rate);
        im += x[i] * sin(TWO_PI * hz * i / rate);
    }

    return 2.0 * sqrt(re * re + im * im) / n;
}

static double rms(const float *x, int n)
{
    double sum = 0.0;
    int i;

    for (i = 0; i < n; i++)
    {
        sum += (double) x[i] * x[i];
    }

    return sqrt(sum / n);
}

/* ---- */

static double through(int from, int to, double hz, double *found)
{
    static float in[SOUND_RATE];
    static float result[SOUND_RATE + 1];
    struct resampler s;
    int skip = to / 50;
    int at = 0;
    int made = 0;
    int i;

    CHECK(resample_init(&s, from, to));

    for (i = 0; i < from; i++)
    {
        in[i] = (float) sin(TWO_PI * hz * i / from);
    }

    /* In uneven pieces: where they are cut must not matter. */
    while (at < from)
    {
        int n = 1 + (at * 7) % 331;

        n = n > from - at ? from - at : n;
        made += resample(&s, in + at, n, result + made);
        at += n;
    }

    CHECK(made == to);

    if (found)
    {
        *found = level(result + skip, to - 2 * skip, hz, to);
    }

    return rms(result + skip, to - 2 * skip);
}

static void test_resampling(void)
{
    static const int rates[] = { 8000, 12000, 24000, 48000 };
    struct resampler s;
    double found;
    int i;

    for (i = 0; i < 4; i++)
    {
        int rate = rates[i];
        double high = rate == 48000 ? 15000.0 : rate * 0.44;

        through(48000, rate, 1000.0, &found);
        CHECK(fabs(found - 1.0) < 0.001);
        through(48000, rate, high, &found);
        CHECK(fabs(found - 1.0) < 0.01);
        /* Nothing but the tone comes out: no images. */
        CHECK(fabs(through(rate, 48000, 1000.0, &found) - sqrt(0.5)) < 0.001);
        CHECK(fabs(found - 1.0) < 0.001);

        if (rate != 48000)
        {
            /* What the low rate can't carry must not fold back into it. */
            CHECK(through(48000, rate, rate * 0.6, NULL) < 0.0003);
            CHECK(through(48000, rate, rate - 1000.0, NULL) < 0.0003);
        }
    }

    CHECK(!resample_init(&s, 44100, 48000));
    CHECK(!resample_init(&s, 0, 48000));
    CHECK(!resample_init(&s, 4000, 48000));
}

static void test_samples(void)
{
    static const float values[] = { 0.0f, 0.5f, -0.5f, 0.25f, -1.0f };
    unsigned char b[4];
    enum sample_format f;
    size_t i;

    for (f = SAMPLE_INT16; f < SAMPLE_FORMATS; f++)
    {
        enum sample_format found;

        for (i = 0; i < 5; i++)
        {
            sample_put(b, f, values[i]);
            CHECK(sample_get(b, f) == values[i]);
        }

        /* Too loud is clipped, never wrapped around. */
        if (f != SAMPLE_FLOAT32)
        {
            sample_put(b, f, 1.5f);
            CHECK(sample_get(b, f) > 0.9999f);
            sample_put(b, f, -1.5f);
            CHECK(sample_get(b, f) == -1.0f);
        }

        CHECK(sample_format_find(sample_format_name(f), &found) && found == f);
    }

    sample_put(b, SAMPLE_INT16, 0.5f);
    CHECK(b[0] == 0x00 && b[1] == 0x40);
    sample_put(b, SAMPLE_INT24, -0.5f);
    CHECK(b[0] == 0 && b[1] == 0 && b[2] == 0xc0);
    sample_put(b, SAMPLE_FLOAT32, NAN);
    CHECK(sample_get(b, SAMPLE_FLOAT32) == 0.0f);
    sample_put(b, SAMPLE_FLOAT32, 7.0f);
    CHECK(sample_get(b, SAMPLE_FLOAT32) == 1.0f);
}

static void test_header(void)
{
    struct stream_header h = { 1, 12000, SAMPLE_INT24, 512, STREAM_RX_AUDIO, 2,
               0x01020304
    };
    unsigned char b[STREAM_HEADER];
    struct stream_header back;
    static const unsigned char expect[STREAM_HEADER] =
    {
        1, 0, 0, 0, 0xe0, 0x2e, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 2, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0,
        4, 3, 2, 1
    };

    stream_put_header(b, &h);
    CHECK(memcmp(b, expect, sizeof(b)) == 0);
    CHECK(stream_get_header(b, sizeof(b), &back));
    CHECK(memcmp(&h, &back, sizeof(h)) == 0);
    CHECK(!stream_get_header(b, sizeof(b) - 1, &back));
}

static void test_settings(void)
{
    struct audio_client *c;

    setup();
    c = audio_find(&a, 1);
    CHECK(c->rate == 48000 && audio_samples(c) == 2048 && c->channels == 2);
    CHECK(c->format == SAMPLE_FLOAT32 && c->buffer_ms == 50);
    audio_set_rate(c, 44100);
    CHECK(c->rate == 48000);
    audio_set_rate(c, 24000);
    CHECK(c->rate == 24000 && audio_samples(c) == 1024);
    audio_set_rate(c, 12000);
    CHECK(audio_samples(c) == 512);
    audio_set_rate(c, 8000);
    CHECK(audio_samples(c) == 256);
    audio_set_samples(c, 5);
    CHECK(audio_samples(c) == 100);
    audio_set_samples(c, 99999);
    CHECK(audio_samples(c) == 2048);
    audio_set_rate(c, 48000);
    audio_set_samples(c, 300);
    audio_set_rate(c, 8000);
    CHECK(audio_samples(c) == 300);
    audio_set_channels(c, 0);
    CHECK(c->channels == 1);
    audio_set_channels(c, 9);
    CHECK(c->channels == 2);
    audio_set_format(c, "INT16");
    CHECK(c->format == SAMPLE_INT16);
    audio_set_format(c, "mp3");
    CHECK(c->format == SAMPLE_INT16);
    audio_set_buffering(c, 1);
    CHECK(c->buffer_ms == 50);
    audio_set_buffering(c, 9999);
    CHECK(c->buffer_ms == 500);
    CHECK(audio_find(&a, 2)->rate == 48000);
    CHECK(audio_find(&a, 0) == NULL && audio_find(&a, 3) == NULL);
}

static void test_receive(void)
{
    static float x[SOUND_RATE];
    struct audio_client *c;
    uint32_t next[3] = { 0, 0, 0 };
    int got[3] = { 0, 0, 0 };
    int i;
    int k;

    setup();
    receive(4800, 1000.0);
    CHECK(n_out == 0 && n_incoming == 0);       /* nobody asked */
    CHECK(!audio_wanted(&a, 0));

    /* Two clients, each in its own way. */
    c = audio_find(&a, 1);
    audio_set_rate(c, 12000);
    audio_set_format(c, "int16");
    audio_set_channels(c, 1);
    audio_rx_enable(c, 0, true);
    audio_rx_enable(audio_find(&a, 2), 0, true);
    CHECK(audio_wanted(&a, 0));

    for (i = 0; i < 100; i++)
    {
        receive(480, 1000.0);
    }

    for (i = 0; i < n_out; i++)
    {
        struct sent *s = &out[i];
        bool first = s->client == 1;
        int size = first ? 2 : 4;

        CHECK(s->h.type == STREAM_RX_AUDIO && s->h.receiver == 0);
        CHECK(s->h.count == next[s->client]++);
        CHECK(s->h.rate == (first ? 12000 : 48000));
        CHECK(s->h.format == (first ? SAMPLE_INT16 : SAMPLE_FLOAT32));
        CHECK(s->h.channels == (first ? 1 : 2));
        CHECK(s->h.length == (first ? 512 : 2048));
        CHECK(s->len == STREAM_HEADER + s->h.length * (unsigned) size);
        got[s->client] += (int)(s->h.length / s->h.channels);

        for (k = 0; first && k < 512; k++)
        {
            x[got[1] - 512 + k] = sample_get(s->data + 2 * k, SAMPLE_INT16);
        }

        for (k = 0; !first && k < 2048; k += 2)
        {
            CHECK(sample_get(s->data + 4 * k, SAMPLE_FLOAT32)
                  == sample_get(s->data + 4 * k + 4, SAMPLE_FLOAT32));
        }
    }

    CHECK(got[1] == 12000 / 512 * 512);
    CHECK(got[2] == 48000 / 1024 * 1024);
    CHECK(fabs(level(x + 240, 11040, 1000.0, 12000.0) - 0.5) < 0.001);

    /* A transmission in between: silence, and the count starts over. */
    n_out = 0;
    audio_pause(&a, 0, true);
    receive(9600, 1000.0);
    CHECK(n_out == 0);
    audio_pause(&a, 0, false);
    receive(9600, 1000.0);
    CHECK(n_out > 0 && out[0].h.count == 0);

    n_out = 0;
    audio_rx_enable(audio_find(&a, 1), 0, false);
    audio_disconnect(&a, 2);
    receive(9600, 1000.0);
    CHECK(n_out == 0 && !audio_wanted(&a, 0));
}

/* Smaller packets asked for while a larger one is half full. */
static void test_shrinking_packets(void)
{
    struct audio_client *c;

    setup();
    c = audio_find(&a, 1);
    audio_rx_enable(c, 0, true);
    receive(960, 1000.0);
    CHECK(n_out == 0);
    audio_set_samples(c, 100);
    receive(480, 1000.0);
    CHECK(n_out > 0 && out[0].h.length == 100);
    CHECK(c->rx[0].filled < 50);
}

static size_t make_audio(unsigned char *b, const struct stream_header *h,
                         double hz, double *phase)
{
    int size = sample_size((enum sample_format) h->format);
    unsigned ch = h->channels ? h->channels : 1;
    uint32_t i;

    stream_put_header(b, h);

    for (i = 0; i < h->length; i++)
    {
        sample_put(b + STREAM_HEADER + i * (unsigned) size,
                   (enum sample_format) h->format, (float)(0.5 * sin(*phase)));

        if (i % ch == ch - 1)
        {
            *phase = fmod(*phase + TWO_PI * hz / h->rate, TWO_PI);
        }
    }

    return STREAM_HEADER + h->length * (unsigned) size;
}

static void test_transmit(void)
{
    static unsigned char b[STREAM_FRAME_MAX];
    struct audio_client *c;
    struct stream_header h;
    double phase = 0.0;
    int64_t asked = 0;
    int answered = 0;
    int i;

    setup();
    c = audio_find(&a, 1);
    audio_set_rate(c, 24000);
    audio_set_format(c, "int24");
    audio_transmit(&a, TXS_CLIENT, 1, 0);
    audio_transmit(&a, TXS_CLIENT, 1, 0);
    CHECK(starts == 1 && stops == 0 && !started_tone);
    CHECK(started_prefill == 2400);
    CHECK(n_out > 0);           /* asked at once */

    /* Three seconds, on a device that plays 10 ms at a time. */
    for (i = 0; i < 300; i++)
    {
        for (; answered < n_out; answered++)
        {
            CHECK(out[answered].client == 1);
            CHECK(out[answered].len == STREAM_HEADER);
            h = out[answered].h;
            CHECK(h.type == STREAM_TX_CHRONO && h.count == (uint32_t) answered);
            CHECK(h.rate == 24000 && h.format == SAMPLE_INT24);
            CHECK(h.channels == 2 && h.length == 1024);
            asked += h.length / 2 * 2;          /* at 48 kHz */
            h.type = STREAM_TX_AUDIO;
            audio_binary(&a, 1, b, make_audio(b, &h, 1500.0, &phase));
        }

        /* Always the buffering ahead of the device, and no more than one
         * packet beyond that. */
        CHECK(asked - clock_played >= 2400);
        CHECK(asked - clock_played < 2400 + 2 * 1024);
        clock_played += 480;
        audio_pump(&a);
    }

    CHECK(n_played == asked);
    CHECK(fabs(level(played + 4800, 96000, 1500.0, 48000.0) - 0.5) < 0.001);
    CHECK(fabs(rms(played + 4800, 96000) - 0.5 * sqrt(0.5)) < 0.001);

    /* Audio that has no business here. */
    n_played = 0;
    h.type = STREAM_TX_AUDIO;
    h.rate = 24000;
    make_audio(b, &h, 1500.0, &phase);
    audio_binary(&a, 2, b, STREAM_HEADER + 3072);       /* someone else */
    CHECK(n_played == 0);
    h.receiver = 1;
    audio_binary(&a, 1, b, make_audio(b, &h, 1500.0, &phase));
    CHECK(n_played == 0);
    h.receiver = 0;
    h.rate = 44100;
    audio_binary(&a, 1, b, make_audio(b, &h, 1500.0, &phase));
    CHECK(n_played == 0);
    h.rate = 0xfffffff0u;
    audio_binary(&a, 1, b, make_audio(b, &h, 1500.0, &phase));
    CHECK(n_played == 0);
    h.rate = 24000;
    h.type = STREAM_RX_AUDIO;
    audio_binary(&a, 1, b, make_audio(b, &h, 1500.0, &phase));
    CHECK(n_played == 0);
    h.type = STREAM_TX_AUDIO;
    make_audio(b, &h, 1500.0, &phase);
    audio_binary(&a, 1, b, STREAM_HEADER - 1);
    audio_binary(&a, 1, b, STREAM_HEADER);
    audio_binary(&a, 1, b, STREAM_HEADER + 5);
    CHECK(n_played == 0);
    /* It claims more than it brings. */
    audio_binary(&a, 1, b, STREAM_HEADER + 60);
    CHECK(n_played == 20);
    /* No channel count, as in TCI 1.8: the client's own setting. */
    n_played = 0;
    h.channels = 0;
    make_audio(b, &h, 1500.0, &phase);
    audio_binary(&a, 1, b, STREAM_HEADER + 3072);
    CHECK(n_played == 1024);
    /* Or any other number, as WSJT-X sends: it still answers in the format it
     * was asked for. */
    b[28] = 1;
    audio_binary(&a, 1, b, STREAM_HEADER + 3072);
    CHECK(n_played == 2048);
    b[28] = b[31] = 0x7f;
    audio_binary(&a, 1, b, STREAM_HEADER + 3072);
    CHECK(n_played == 3072);

    n_out = n_played = 0;
    audio_transmit(&a, TXS_RADIO, 0, -1);
    CHECK(stops == 1);
    audio_binary(&a, 1, b, STREAM_HEADER + 3072);
    clock_played += 48000;
    audio_pump(&a);
    CHECK(n_out == 0 && n_played == 0);

    /* tcid's own tone asks nobody. */
    audio_transmit(&a, TXS_TONE, 1, 0);
    CHECK(starts == 2 && started_tone);
    audio_binary(&a, 1, b, STREAM_HEADER + 3072);
    CHECK(n_out == 0 && n_played == 0);
    audio_transmit(&a, TXS_CLIENT, 1, 0);
    CHECK(stops == 2 && starts == 3 && !started_tone);
    CHECK(out[0].h.count == 0);
}

static int warnings;

static void on_news(void *arg)
{
    (void) arg;
}

/* A second of a tone this loud. */
static void loud(struct pipe *pipe, double level)
{
    float x[480];
    int64_t before = pipe->warned_at;
    int i;
    int k;

    for (k = 0; k < 100; k++)
    {
        for (i = 0; i < 480; i++)
        {
            double v = level * sin(TWO_PI * 1000.0 * i / SOUND_RATE);

            x[i] = (float)(v > 1.0 ? 1.0 : v < -1.0 ? -1.0 : v);
        }

        pipe_put(pipe, x, 480, 1);
    }

    warnings += pipe->warned_at != before;
}

static void test_too_loud(void)
{
    static struct pipe pipe;

    pipe_init(&pipe, on_news, NULL);
    loud(&pipe, 2.0);
    CHECK(warnings == 0);       /* nobody is listening */
    pipe_listen(&pipe, true);
    loud(&pipe, 0.95);
    CHECK(warnings == 0);
    loud(&pipe, 1.4);
    CHECK(warnings == 1);
    loud(&pipe, 1.4);
    CHECK(warnings == 1);       /* once is enough for a while */
    pipe.warned_at -= 61000;
    loud(&pipe, 1.4);
    CHECK(warnings == 2);
    pipe_destroy(&pipe);
}

static void nothing(struct pipe *pipe, int seconds)
{
    static const float zeros[SOUND_RATE];

    while (seconds-- > 0)
    {
        pipe_put(pipe, zeros, SOUND_RATE, 1);
    }
}

static void test_completely_silent(void)
{
    static struct pipe pipe;
    int64_t told;

    pipe_init(&pipe, on_news, NULL);
    nothing(&pipe, 20);
    CHECK(!pipe.silence_told_at);       /* nobody is listening */
    pipe_listen(&pipe, true);
    nothing(&pipe, 9);
    loud(&pipe, 0.00001);               /* a quiet band is not silence */
    nothing(&pipe, 9);
    CHECK(!pipe.silence_told_at);
    nothing(&pipe, 1);
    CHECK(pipe.silence_told_at);
    told = pipe.silence_told_at -= 601000;
    nothing(&pipe, 30);
    CHECK(pipe.silence_told_at == told);        /* once for each silence */
    loud(&pipe, 0.1);
    nothing(&pipe, 10);
    CHECK(pipe.silence_told_at > told);
    told = pipe.silence_told_at -= 60000;
    loud(&pipe, 0.1);
    nothing(&pipe, 10);
    CHECK(pipe.silence_told_at == told);        /* and not often */
    pipe_destroy(&pipe);
}

static void test_names(void)
{
    static const char *const names[] =
    {
        "MacBook Air Microphone", "USB Audio CODEC", "USB Audio CODEC 2",
        "AetherSDR DAX 1"
    };

    CHECK(sound_match("usb audio codec", names, 4) == 1);
    CHECK(sound_match("CODEC 2", names, 4) == 2);
    CHECK(sound_match("dax", names, 4) == 3);
    CHECK(sound_match("USB", names, 4) == -2);
    CHECK(sound_match("X6200", names, 4) == -1);
    CHECK(sound_match("", names, 4) == -1);
    CHECK(sound_match("dax", names, 0) == -1);
    CHECK(sound_is_dax("AetherSDR TX") && sound_is_dax("DAX Audio TX (FlexRa"));
    CHECK(sound_is_dax("CommonRadioAudio In 1"));
    CHECK(!sound_is_dax("USB Audio CODEC") && !sound_is_dax("dummy"));
}

int main(void)
{
    test_resampling();
    test_samples();
    test_header();
    test_settings();
    test_receive();
    test_shrinking_packets();
    test_transmit();
    test_too_loud();
    test_completely_silent();
    test_names();
    return DONE();
}
