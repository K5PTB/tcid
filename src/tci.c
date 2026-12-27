/*
 * tci.c - TCI 2.1 text commands: parsing and small helpers
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "tci.h"

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static char *trim(char *s)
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

enum tci_parse tci_next(const char **pos, struct tci_cmd *cmd)
{
    const char *start = *pos;
    const char *end = strchr(start, ';');
    size_t len;
    char *p;
    char *next;

    cmd->name = cmd->buf;
    cmd->argc = 0;
    cmd->buf[0] = '\0';

    if (!end)
    {
        return TCI_END;
    }

    *pos = end + 1;
    len = (size_t)(end - start);

    if (len >= sizeof(cmd->buf))
    {
        return TCI_BAD;
    }

    memcpy(cmd->buf, start, len);
    cmd->buf[len] = '\0';

    next = strchr(cmd->buf, ':');

    if (next)
    {
        *next++ = '\0';
    }

    cmd->name = trim(cmd->buf);

    for (p = cmd->name; *p; p++)
    {
        *p = (char) tolower((unsigned char) *p);
    }

    if (!cmd->name[0])
    {
        return TCI_BAD;
    }

    while (next)
    {
        char *arg = next;

        next = strchr(arg, ',');

        if (next)
        {
            *next++ = '\0';
        }

        arg = trim(arg);

        if (arg[0])
        {
            if (cmd->argc == TCI_MAX_ARGS)
            {
                return TCI_BAD;
            }

            cmd->argv[cmd->argc++] = arg;
        }
    }

    return TCI_OK;
}

bool tci_arg_bool(const struct tci_cmd *cmd, int i)
{
    return i < cmd->argc
           && (strcasecmp(cmd->argv[i], "true") == 0
               || strcmp(cmd->argv[i], "1") == 0);
}

bool tci_arg_int(const struct tci_cmd *cmd, int i, int64_t *value)
{
    char *end;
    double d;

    if (i >= cmd->argc)
    {
        return false;
    }

    d = strtod(cmd->argv[i], &end);

    if (end == cmd->argv[i] || *end != '\0' || !isfinite(d) || fabs(d) > 1e15)
    {
        return false;
    }

    *value = llround(d);
    return true;
}

void tci_cw_unescape(char *text)
{
    for (; *text; text++)
    {
        switch (*text)
        {
        case '^':
            *text = ':';
            break;

        case '~':
            *text = ',';
            break;

        case '*':
            *text = ';';
            break;

        default:
            break;
        }
    }
}

void tci_clean(char *out, size_t size, const char *in)
{
    size_t n = 0;

    if (size == 0)
    {
        return;
    }

    for (; in && *in && n + 1 < size; in++)
    {
        unsigned char c = (unsigned char) *in;

        if (c >= 0x20 && c < 0x7f && c != ':' && c != ',' && c != ';')
        {
            out[n++] = (char) c;
        }
    }

    out[n] = '\0';
}
