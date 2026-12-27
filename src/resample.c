/*
 * resample.c - between a sound device's 48 kHz and the rates TCI offers
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "resample.h"

#include <math.h>
#include <string.h>

#define PI    3.14159265358979323846
#define BETA  7.857             /* Kaiser window: 80 dB */

static float filters[RESAMPLE_FACTOR + 1][RESAMPLE_TAPS];

static double bessel_i0(double x)
{
    double sum = 1.0;
    double term = 1.0;
    int k;

    for (k = 1; k < 40; k++)
    {
        term *= (x / (2.0 * k)) * (x / (2.0 * k));
        sum += term;
    }

    return sum;
}

/* Passes up to 0.45 of the low rate and stops from 0.55 of it. */
static const float *filter_for(int factor)
{
    float *h = filters[factor];
    int taps = RESAMPLE_SPAN * factor + 1;
    double middle = (taps - 1) / 2.0;
    double coef[RESAMPLE_TAPS];
    double sum = 0.0;
    int i;

    if (h[(taps - 1) / 2] != 0.0f)
    {
        return h;
    }

    for (i = 0; i < taps; i++)
    {
        double t = i - middle;
        double x = t / middle;
        double sinc = t == 0.0 ? 1.0 : sin(PI * t / factor) * factor / (PI * t);

        coef[i] = sinc * bessel_i0(BETA * sqrt(1.0 - x * x));
        sum += coef[i];
    }

    for (i = 0; i < taps; i++)
    {
        h[i] = (float)(coef[i] / sum);
    }

    return h;
}

bool resample_init(struct resampler *s, int from, int to)
{
    int high = from > to ? from : to;
    int low = from > to ? to : from;

    memset(s, 0, sizeof(*s));
    s->factor = 1;

    if (high != SOUND_RATE || low <= 0 || high % low
            || high / low > RESAMPLE_FACTOR)
    {
        return false;
    }

    s->factor = high / low;
    s->up = to > from;
    s->keep = s->up ? RESAMPLE_SPAN + 1 : RESAMPLE_SPAN * s->factor + 1;

    if (s->factor > 1)
    {
        filter_for(s->factor);
    }

    return true;
}

int resample(struct resampler *s, const float *in, int n, float *out)
{
    const float *h;
    int made = 0;
    int i;
    int k;
    int p;

    if (s->factor == 1)
    {
        memcpy(out, in, (size_t) n * sizeof(*in));
        return n;
    }

    h = filter_for(s->factor);

    for (i = 0; i < n; i++)
    {
        const float *x;

        s->past[s->at] = s->past[s->at + s->keep] = in[i];
        s->at = (s->at + 1) % s->keep;
        x = &s->past[s->at];    /* the oldest one kept */

        if (s->up)
        {
            for (p = 0; p < s->factor; p++)
            {
                /* The filter is the same both ways, so the newest sample
                 * may meet its start. */
                float sum = p == 0 ? h[RESAMPLE_SPAN * s->factor] * x[0]
                            : 0.0f;

                for (k = 0; k < RESAMPLE_SPAN; k++)
                {
                    sum += h[p + k * s->factor] * x[RESAMPLE_SPAN - k];
                }

                out[made++] = sum * (float) s->factor;
            }
        }
        else if (++s->phase == s->factor)
        {
            float sum = 0.0f;

            s->phase = 0;

            for (k = 0; k < s->keep; k++)
            {
                sum += h[k] * x[k];
            }

            out[made++] = sum;
        }
    }

    return made;
}
