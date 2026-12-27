/*
 * stream.c - TCI's binary audio frames (3.4), as bytes
 *
 * Everything is little-endian, as on every computer that runs a TCI program.
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "stream.h"

#include <math.h>
#include <string.h>
#include <strings.h>

static const struct
{
    const char *name;
    int size;
} formats[SAMPLE_FORMATS] =
{
    [SAMPLE_INT16] = { "int16", 2 },
    [SAMPLE_INT24] = { "int24", 3 },
    [SAMPLE_INT32] = { "int32", 4 },
    [SAMPLE_FLOAT32] = { "float32", 4 },
};

int sample_size(enum sample_format format)
{
    return formats[format].size;
}

const char *sample_format_name(enum sample_format format)
{
    return formats[format].name;
}

bool sample_format_find(const char *name, enum sample_format *format)
{
    int i;

    for (i = 0; i < SAMPLE_FORMATS; i++)
    {
        if (strcasecmp(name, formats[i].name) == 0)
        {
            *format = (enum sample_format) i;
            return true;
        }
    }

    return false;
}

static void put(unsigned char *to, uint32_t v, int bytes)
{
    int i;

    for (i = 0; i < bytes; i++)
    {
        to[i] = (unsigned char)(v >> (8 * i));
    }
}

static uint32_t get(const unsigned char *from, int bytes)
{
    uint32_t v = 0;
    int i;

    for (i = 0; i < bytes; i++)
    {
        v |= (uint32_t) from[i] << (8 * i);
    }

    return v;
}

void stream_put_header(unsigned char *frame, const struct stream_header *h)
{
    memset(frame, 0, STREAM_HEADER);    /* codec, crc and reserv are 0 */
    put(frame, h->receiver, 4);
    put(frame + 4, h->rate, 4);
    put(frame + 8, h->format, 4);
    put(frame + 20, h->length, 4);
    put(frame + 24, h->type, 4);
    put(frame + 28, h->channels, 4);
    put(frame + 32, h->count, 4);
}

bool stream_get_header(const unsigned char *frame, size_t len,
                       struct stream_header *h)
{
    if (len < STREAM_HEADER)
    {
        return false;
    }

    h->receiver = get(frame, 4);
    h->rate = get(frame + 4, 4);
    h->format = get(frame + 8, 4);
    h->length = get(frame + 20, 4);
    h->type = get(frame + 24, 4);
    h->channels = get(frame + 28, 4);
    h->count = get(frame + 32, 4);
    return true;
}

void sample_put(unsigned char *to, enum sample_format format, float x)
{
    uint32_t bits;

    if (format == SAMPLE_FLOAT32)
    {
        memcpy(&bits, &x, 4);
        put(to, bits, 4);
        return;
    }

    {
        int size = sample_size(format);
        double full = (double)(1u << (8 * size - 1));
        double v = floor((double) x * full + 0.5);

        v = v > full - 1.0 ? full - 1.0 : v < -full ? -full : v;
        put(to, (uint32_t)(int32_t) v, size);
    }
}

float sample_get(const unsigned char *from, enum sample_format format)
{
    int size = sample_size(format);
    uint32_t bits = get(from, size);
    float x;

    if (format == SAMPLE_FLOAT32)
    {
        memcpy(&x, &bits, 4);

        /* Not a number, or far too loud: never let it near a transmitter. */
        if (!isfinite(x))
        {
            return 0.0f;
        }
    }
    else
    {
        /* Up to the top of the word and back, for the sign. */
        int32_t v = (int32_t)(bits << (32 - 8 * size));

        x = (float)((double) v / 2147483648.0);
    }

    return x > 1.0f ? 1.0f : x < -1.0f ? -1.0f : x;
}
