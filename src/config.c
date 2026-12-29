/*
 * config.c - tcid's settings
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

void config_defaults(struct config *c)
{
    memset(c, 0, sizeof(*c));
    snprintf(c->listen, sizeof(c->listen), "local");
    c->port = 50002;
    c->link_timeout_s = 3;
    c->tune_limit_s = 30;
}

struct radio_config *config_add_radio(struct config *c)
{
    struct radio_config *r;

    if (c->n_radios == MAX_RADIOS)
    {
        return NULL;
    }

    r = &c->radio[c->n_radios++];
    memset(r, 0, sizeof(*r));
    r->poll_ms = 200;
    return r;
}

struct radio_config *config_first_radio(struct config *c)
{
    return c->n_radios ? &c->radio[0] : config_add_radio(c);
}

static bool number(const char *key, const char *value, long low, long high,
                   int *out, char *err, size_t errlen)
{
    char *end;
    long n = strtol(value, &end, 10);

    if (end == value || *end || n < low || n > high)
    {
        snprintf(err, errlen, "%s must be a number from %ld to %ld, not \"%s\"",
                 key, low, high, value);
        return false;
    }

    *out = (int) n;
    return true;
}

static bool text(const char *key, const char *value, char *out, size_t size,
                 char *err, size_t errlen)
{
    if (strlen(value) >= size)
    {
        snprintf(err, errlen, "%s is too long", key);
        return false;
    }

    snprintf(out, size, "%s", value);
    return true;
}

bool config_set(struct config *c, struct radio_config *r, const char *key,
                const char *value, char *err, size_t errlen)
{
    if (!r)
    {
        if (strcasecmp(key, "listen") == 0)
        {
            return text(key, value, c->listen, sizeof(c->listen), err, errlen);
        }

        if (strcasecmp(key, "port") == 0)
        {
            return number(key, value, 1, 65535, &c->port, err, errlen);
        }

        if (strcasecmp(key, "link_timeout") == 0)
        {
            return number(key, value, 1, 60, &c->link_timeout_s, err, errlen);
        }

        if (strcasecmp(key, "tune_limit") == 0)
        {
            return number(key, value, 1, 600, &c->tune_limit_s, err, errlen);
        }

        if (strcasecmp(key, "allow_origin") == 0)
        {
            return text(key, value, c->allow_origin, sizeof(c->allow_origin),
                        err, errlen);
        }

        snprintf(err, errlen, "unknown setting \"%s\"", key);
        return false;
    }

    if (strcasecmp(key, "model") == 0)
    {
        return number(key, value, 1, 999999, &r->model, err, errlen);
    }

    if (strcasecmp(key, "device") == 0)
    {
        return text(key, value, r->device, sizeof(r->device), err, errlen);
    }

    if (strcasecmp(key, "speed") == 0)
    {
        return number(key, value, 1, 4000000, &r->speed, err, errlen);
    }

    if (strcasecmp(key, "audio") == 0)
    {
        return text(key, value, r->audio_in, sizeof(r->audio_in), err, errlen)
               && text(key, value, r->audio_out, sizeof(r->audio_out), err,
                       errlen);
    }

    if (strcasecmp(key, "audio_in") == 0)
    {
        return text(key, value, r->audio_in, sizeof(r->audio_in), err, errlen);
    }

    if (strcasecmp(key, "audio_out") == 0)
    {
        return text(key, value, r->audio_out, sizeof(r->audio_out), err,
                    errlen);
    }

    if (strcasecmp(key, "tx_modes") == 0)
    {
        if (strcasecmp(value, "data") == 0)
        {
            r->tx_modes = TX_MODES_DATA;
        }
        else if (strcasecmp(value, "any") == 0)
        {
            r->tx_modes = TX_MODES_ANY;
        }
        else
        {
            snprintf(err, errlen, "tx_modes must be data or any, not \"%s\"",
                     value);
            return false;
        }

        return true;
    }

    if (strcasecmp(key, "poll") == 0)
    {
        return number(key, value, 20, 10000, &r->poll_ms, err, errlen);
    }

    if (strcasecmp(key, "hamlib") == 0)
    {
        const char *eq = strchr(value, '=');

        if (!eq || eq == value)
        {
            snprintf(err, errlen, "hamlib needs name=value, not \"%s\"", value);
            return false;
        }

        if (r->n_conf == MAX_CONF)
        {
            snprintf(err, errlen, "more than %d hamlib settings", MAX_CONF);
            return false;
        }

        if (!text(key, value, r->conf[r->n_conf], sizeof(r->conf[0]), err,
                  errlen))
        {
            return false;
        }

        r->n_conf++;
        return true;
    }

    snprintf(err, errlen, "unknown radio setting \"%s\"", key);
    return false;
}

static char *strip(char *s)
{
    char *end;

    while (isspace((unsigned char) *s))
    {
        s++;
    }

    end = s + strlen(s);

    while (end > s && isspace((unsigned char) end[-1]))
    {
        end--;
    }

    *end = '\0';
    return s;
}

bool config_read(struct config *c, const char *path, char *err, size_t errlen)
{
    FILE *f = fopen(path, "r");
    struct radio_config *radio = NULL;
    char line[512];
    char why[256];
    int n = 0;
    bool ok = true;

    if (!f)
    {
        snprintf(err, errlen, "can't read %s", path);
        return false;
    }

    while (ok && fgets(line, sizeof(line), f))
    {
        char *s = strip(line);
        char *eq;

        n++;

        if (!*s || *s == '#')
        {
            continue;
        }

        if (*s == '[')
        {
            if (strcasecmp(s, "[tcid]") == 0)
            {
                radio = NULL;
            }
            else if (strcasecmp(s, "[radio]") == 0)
            {
                radio = config_add_radio(c);

                if (!radio)
                {
                    snprintf(why, sizeof(why), "more than %d radios",
                             MAX_RADIOS);
                    ok = false;
                }
            }
            else
            {
                snprintf(why, sizeof(why), "unknown section %.60s", s);
                ok = false;
            }

            continue;
        }

        eq = strchr(s, '=');

        if (!eq)
        {
            snprintf(why, sizeof(why), "expected name = value");
            ok = false;
            continue;
        }

        *eq = '\0';
        ok = config_set(c, radio, strip(s), strip(eq + 1), why, sizeof(why));
    }

    fclose(f);

    if (!ok)
    {
        snprintf(err, errlen, "%s, line %d: %s", path, n, why);
    }

    return ok;
}

bool config_check(const struct config *c, char *err, size_t errlen)
{
    int i;

    if (c->n_radios == 0 || c->radio[0].model == 0)
    {
        snprintf(err, errlen, "no radio given (use -m MODEL, or a settings "
                 "file; -l lists the models)");
        return false;
    }

    if (c->n_radios > MAX_RADIOS_NOW)
    {
        snprintf(err, errlen, "this version of tcid supports one radio, and "
                 "the settings have %d", c->n_radios);
        return false;
    }

    for (i = 0; i < c->n_radios; i++)
    {
        if (c->radio[i].model == 0)
        {
            snprintf(err, errlen, "radio %d has no model", i + 1);
            return false;
        }
    }

    return true;
}
