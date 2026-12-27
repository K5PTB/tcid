/*
 * resample.h - between a sound device's 48 kHz and the rates TCI offers
 *
 * All of them divide 48 kHz, so one low-pass filter does the job.
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TCID_RESAMPLE_H
#define TCID_RESAMPLE_H

#include <stdbool.h>

#define SOUND_RATE        48000
#define RESAMPLE_FACTOR   6         /* the most: 48 to 8 kHz */
#define RESAMPLE_SPAN     50        /* filter length, in low-rate samples */
#define RESAMPLE_TAPS     (RESAMPLE_SPAN * RESAMPLE_FACTOR + 1)

struct resampler
{
    int factor;
    bool up;
    int keep;                   /* input samples the filter needs */
    int at;
    int phase;
    float past[2 * RESAMPLE_TAPS];      /* twice over, so it never wraps */
};

/* One of the two rates is SOUND_RATE. False if tcid can't convert them. */
bool resample_init(struct resampler *s, int from, int to);

/* Returns the number of samples put in `out`, which needs room for
 * n * factor going up, or n / factor + 1 going down. */
int resample(struct resampler *s, const float *in, int n, float *out);

#endif
