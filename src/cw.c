/*
 * cw.c - CW text as TCI sends it
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "cw.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void cw_macro_text(char *out, size_t size, const char *arg)
{
    size_t n = 0;

    for (; *arg && n + 1 < size; arg++)
    {
        if (*arg != '<' && *arg != '>' && *arg != '|')
        {
            out[n++] = *arg;
        }
    }

    out[n] = '\0';
    tci_cw_unescape(out);
}

static void append(char *out, size_t size, const char *part)
{
    size_t len = strlen(out);

    while (*part == ' ')
    {
        part++;
    }

    while (len && out[len - 1] == ' ')
    {
        out[--len] = '\0';
    }

    if (*part)
    {
        snprintf(out + len, size - len, "%s%s", len ? " " : "", part);
    }
}

void cw_msg_text(char *out, size_t size, const struct tci_cmd *cmd)
{
    char part[TCI_MAX_CMD];
    char *dollar;
    int times = 1;

    out[0] = '\0';

    if (cmd->argc < 3)
    {
        return;
    }

    if (strcmp(cmd->argv[1], "_") != 0)
    {
        cw_macro_text(part, sizeof(part), cmd->argv[1]);
        append(out, size, part);
    }

    snprintf(part, sizeof(part), "%s", cmd->argv[2]);
    dollar = strchr(part, '$');

    if (dollar)
    {
        *dollar = '\0';
        times = atoi(dollar + 1);
        times = times < 1 ? 1 : times > 9 ? 9 : times;
    }

    tci_cw_unescape(part);

    while (times-- > 0)
    {
        append(out, size, part);
    }

    if (cmd->argc > 3)
    {
        cw_macro_text(part, sizeof(part), cmd->argv[3]);
        append(out, size, part);
    }
}

/* Dot lengths in a character, without the gap after it. */
static int units(int c)
{
    static const char *const letters[26] =
    {
        ".-", "-...", "-.-.", "-..", ".", "..-.", "--.", "....", "..",
        ".---", "-.-", ".-..", "--", "-.", "---", ".--.", "--.-", ".-.",
        "...", "-", "..-", "...-", ".--", "-..-", "-.--", "--.."
    };
    static const char *const digits[10] =
    {
        "-----", ".----", "..---", "...--", "....-", ".....", "-....",
        "--...", "---..", "----."
    };
    const char *code = "..--..";        /* punctuation has about six marks */
    int n = 0;

    c = toupper(c);

    if (c >= 'A' && c <= 'Z')
    {
        code = letters[c - 'A'];
    }
    else if (c >= '0' && c <= '9')
    {
        code = digits[c - '0'];
    }

    for (; *code; code++)
    {
        n += (*code == '-' ? 3 : 1) + (code[1] ? 1 : 0);
    }

    return n;
}

int64_t cw_duration_ms(const char *text, int wpm)
{
    int64_t n = 0;

    if (wpm < 1)
    {
        wpm = 1;
    }

    for (; *text; text++)
    {
        /* 3 between letters; a space makes that 7. */
        n += *text == ' ' ? 4 : units((unsigned char) *text) + 3;
    }

    return n * 1200 / wpm;
}
