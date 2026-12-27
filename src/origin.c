/*
 * origin.c - which web pages may connect
 *
 * tcid has no login, so without this any page open in a browser on the
 * network could key the radio.
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "server.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

/* "http://name:port/..." or "name:port" to "name". */
static void host_part(char *out, size_t size, const char *url)
{
    const char *p = strstr(url, "://");
    size_t n;

    p = p ? p + 3 : url;

    if (*p == '[')
    {
        p++;
        n = strcspn(p, "]");
    }
    else
    {
        n = strcspn(p, ":/");
    }

    snprintf(out, size, "%.*s", (int) n, p);
}

/* A name can be pointed at any address by whoever owns it, so only a plain
 * address, or localhost, proves the page came from this computer. */
static bool is_address(const char *host)
{
    const char *p;
    bool dots = true;

    if (strcasecmp(host, "localhost") == 0)
    {
        return true;
    }

    if (strchr(host, ':'))
    {
        return strspn(host, "0123456789abcdefABCDEF:.%") >= strcspn(host, "%");
    }

    for (p = host; *p; p++)
    {
        dots = dots && (isdigit((unsigned char) *p) || *p == '.');
    }

    return host[0] && dots;
}

bool origin_allowed(const char *origin, const char *host, const char *allowed)
{
    char from[256];
    char to[256];
    const char *p = allowed;

    if (!origin || !origin[0])
    {
        return true;
    }

    host_part(from, sizeof(from), origin);
    host_part(to, sizeof(to), host ? host : "");

    while (p && *p)
    {
        size_t n;

        p += strspn(p, ", ");
        n = strcspn(p, ", ");

        if (n && ((n == 1 && *p == '*')
                  || (n == strlen(from) && strncasecmp(p, from, n) == 0)))
        {
            return true;
        }

        p += n;
    }

    return is_address(from) && strcasecmp(from, to) == 0;
}
