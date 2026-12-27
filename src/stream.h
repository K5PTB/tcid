/*
 * stream.h - TCI's binary audio frames (3.4), as bytes
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TCID_STREAM_H
#define TCID_STREAM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define STREAM_HEADER       64
#define STREAM_SAMPLES_MIN  100
#define STREAM_SAMPLES_MAX  2048
#define STREAM_FRAME_MAX    (STREAM_HEADER + STREAM_SAMPLES_MAX * 4)
/* The data field of the specification's own structure. */
#define STREAM_DATA_MAX     16384

enum stream_type
{
    STREAM_RX_AUDIO = 1,
    STREAM_TX_AUDIO = 2,
    STREAM_TX_CHRONO = 3
};

enum sample_format
{
    SAMPLE_INT16,
    SAMPLE_INT24,
    SAMPLE_INT32,
    SAMPLE_FLOAT32,
    SAMPLE_FORMATS
};

struct stream_header
{
    uint32_t receiver;
    uint32_t rate;
    uint32_t format;
    uint32_t length;            /* samples, all channels together */
    uint32_t type;
    uint32_t channels;
    uint32_t count;
};

int sample_size(enum sample_format format);
const char *sample_format_name(enum sample_format format);
bool sample_format_find(const char *name, enum sample_format *format);

void stream_put_header(unsigned char *frame, const struct stream_header *h);
bool stream_get_header(const unsigned char *frame, size_t len,
                       struct stream_header *h);
void sample_put(unsigned char *to, enum sample_format format, float x);
float sample_get(const unsigned char *from, enum sample_format format);

#endif
