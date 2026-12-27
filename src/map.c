/*
 * map.c - conversions between TCI's units and names and Hamlib's
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "map.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "tci.h"

/* In the order AetherSDR lists them. A name may stand for several Hamlib
 * modes: the first one the radio offers is used. */
static const struct
{
    const char *name;
    rmode_t mode;
} mode_names[] =
{
    { "usb",  RIG_MODE_USB },
    { "lsb",  RIG_MODE_LSB },
    { "cw",   RIG_MODE_CW },
    { "cwr",  RIG_MODE_CWR },
    { "am",   RIG_MODE_AM },
    { "sam",  RIG_MODE_SAM },
    { "sam",  RIG_MODE_AMS },
    { "dsb",  RIG_MODE_DSB },
    { "fm",   RIG_MODE_FM },
    { "nfm",  RIG_MODE_FMN },
    { "digu", RIG_MODE_PKTUSB },
    { "digl", RIG_MODE_PKTLSB },
    { "rtty", RIG_MODE_RTTY },
};

#define N_MODE_NAMES (sizeof(mode_names) / sizeof(mode_names[0]))

void map_mode_name(rmode_t mode, char *out, size_t size)
{
    size_t i;

    for (i = 0; i < N_MODE_NAMES; i++)
    {
        if (mode_names[i].mode == mode)
        {
            snprintf(out, size, "%s", mode_names[i].name);
            return;
        }
    }

    tci_clean(out, size, mode == RIG_MODE_NONE ? "" : rig_strrmode(mode));

    for (i = 0; out[i]; i++)
    {
        out[i] = (char) tolower((unsigned char) out[i]);
    }
}

rmode_t map_mode_find(const char *name, rmode_t modes)
{
    size_t i;
    int bit;

    for (i = 0; i < N_MODE_NAMES; i++)
    {
        if (strcasecmp(mode_names[i].name, name) == 0
                && (modes & mode_names[i].mode))
        {
            return mode_names[i].mode;
        }
    }

    /* A client that asks for narrow FM on a radio with one FM gets that FM. */
    if (strcasecmp(name, "nfm") == 0 && (modes & RIG_MODE_FM))
    {
        return RIG_MODE_FM;
    }

    for (bit = 0; bit < 63; bit++)
    {
        rmode_t mode = (rmode_t) 1 << bit;
        char other[32];

        if (modes & mode)
        {
            map_mode_name(mode, other, sizeof(other));

            if (other[0] && strcasecmp(other, name) == 0)
            {
                return mode;
            }
        }
    }

    return RIG_MODE_NONE;
}

static void add_name(char *out, size_t size, const char *name)
{
    size_t len = strlen(out);
    size_t n = strlen(name);
    const char *p = out;

    if (!n)
    {
        return;
    }

    while ((p = strstr(p, name)) != NULL)
    {
        if ((p == out || p[-1] == ',') && (p[n] == ',' || p[n] == '\0'))
        {
            return;
        }

        p += n;
    }

    if (len + n + 2 <= size)
    {
        snprintf(out + len, size - len, "%s%s", len ? "," : "", name);
    }
}

void map_mode_list(rmode_t modes, char *out, size_t size)
{
    size_t i;
    int bit;

    out[0] = '\0';

    for (i = 0; i < N_MODE_NAMES; i++)
    {
        if (modes & mode_names[i].mode)
        {
            add_name(out, size, mode_names[i].name);
        }
    }

    for (bit = 0; bit < 63; bit++)
    {
        rmode_t mode = (rmode_t) 1 << bit;

        if (modes & mode)
        {
            char name[32];

            map_mode_name(mode, name, sizeof(name));
            add_name(out, size, name);
        }
    }
}

bool map_mode_is_data(rmode_t mode)
{
    return (mode & (RIG_MODE_PKTUSB | RIG_MODE_PKTLSB | RIG_MODE_PKTFM
                    | RIG_MODE_PKTFMN | RIG_MODE_PKTAM | RIG_MODE_RTTY
                    | RIG_MODE_RTTYR)) != 0;
}

bool map_mode_is_cw(rmode_t mode)
{
    return (mode & (RIG_MODE_CW | RIG_MODE_CWR | RIG_MODE_CWN)) != 0;
}

void map_filter_edges(rmode_t mode, int width, int *low, int *high)
{
    int centre = 0;

    if (width < 0)
    {
        width = 0;
    }

    /* The same centers as AetherSDR's Icom backend (passbandCentreHz). */
    switch (mode)
    {
    case RIG_MODE_USB:
    case RIG_MODE_PKTUSB:
    case RIG_MODE_ECSSUSB:
    case RIG_MODE_USBD1:
    case RIG_MODE_USBD2:
    case RIG_MODE_USBD3:
        centre = 1500;
        break;

    case RIG_MODE_LSB:
    case RIG_MODE_PKTLSB:
    case RIG_MODE_ECSSLSB:
    case RIG_MODE_LSBD1:
    case RIG_MODE_LSBD2:
    case RIG_MODE_LSBD3:
        centre = -1500;
        break;

    case RIG_MODE_RTTY:
        centre = -(150 + width / 2);
        break;

    case RIG_MODE_RTTYR:
        centre = 150 + width / 2;
        break;

    default:
        break;
    }

    *low = centre - width / 2;
    *high = centre + width / 2;
}

int map_db_from_percent(int percent)
{
    int db;

    if (percent <= 0)
    {
        return -60;
    }

    if (percent > 100)
    {
        percent = 100;
    }

    db = (int) lround(20.0 * log10(percent / 100.0));
    return db < -60 ? -60 : db;
}

int map_percent_from_db(double db)
{
    int percent;

    if (db <= -60.0)
    {
        return 0;
    }

    if (db > 0.0)
    {
        db = 0.0;
    }

    percent = (int) lround(100.0 * pow(10.0, db / 20.0));
    return percent < 1 ? 1 : percent;
}

const char *map_agc_name(int agc)
{
    switch (agc)
    {
    case AGC_OFF:
        return "off";

    case AGC_FAST:
        return "fast";

    default:
        return "normal";
    }
}

bool map_agc_find(const char *name, int *agc)
{
    static const int all[] = { AGC_OFF, AGC_NORMAL, AGC_FAST };
    size_t i;

    for (i = 0; i < sizeof(all) / sizeof(all[0]); i++)
    {
        if (strcasecmp(name, map_agc_name(all[i])) == 0)
        {
            *agc = all[i];
            return true;
        }
    }

    return false;
}

int map_agc_from_hamlib(int level)
{
    switch (level)
    {
    case RIG_AGC_OFF:
        return AGC_OFF;

    case RIG_AGC_SUPERFAST:
    case RIG_AGC_FAST:
        return AGC_FAST;

    default:
        return AGC_NORMAL;
    }
}

bool map_agc_to_hamlib(int agc, const enum agc_level_e *levels, int count,
                       int *level)
{
    static const enum agc_level_e off[] = { RIG_AGC_OFF };
    static const enum agc_level_e fast[] = { RIG_AGC_FAST, RIG_AGC_SUPERFAST };
    static const enum agc_level_e normal[] =
    { RIG_AGC_MEDIUM, RIG_AGC_AUTO, RIG_AGC_ON, RIG_AGC_SLOW, RIG_AGC_LONG };
    const enum agc_level_e *want = normal;
    int n = 5;
    int i;
    int j;

    if (agc == AGC_OFF)
    {
        want = off;
        n = 1;
    }
    else if (agc == AGC_FAST)
    {
        want = fast;
        n = 2;
    }

    if (count <= 0)
    {
        *level = want[0];
        return true;
    }

    for (i = 0; i < n; i++)
    {
        for (j = 0; j < count; j++)
        {
            if (levels[j] == want[i])
            {
                *level = want[i];
                return true;
            }
        }
    }

    return false;
}

int map_dbm_from_s9(int db_over_s9, int64_t hz)
{
    /* S9 is -73 dBm below 30 MHz and -93 dBm above. */
    return db_over_s9 + (hz >= 30000000 ? -93 : -73);
}
