/*
 * main.c - tcid, a TCI server for radios supported by Hamlib
 *
 * The command line follows Hamlib's rigctld (tests/rigctld.c), by Stephane
 * Fillod, Nate Bargmann and the Hamlib Group.
 *
 *   This program is free software; you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation; either version 2 of the License, or
 *   (at your option) any later version.
 *
 *   This program is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *   GNU General Public License for more details.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <hamlib/rig.h>

#include "config.h"
#include "net.h"
#include "radio.h"
#include "server.h"
#include "sound.h"
#include "util.h"

#ifndef TCID_VERSION
#define TCID_VERSION "0.0"
#endif

/* Options without a letter */
enum
{
    OPT_AUDIO = 256,
    OPT_AUDIO_IN,
    OPT_AUDIO_OUT,
    OPT_LIST_AUDIO,
    OPT_TX_MODES
};

#define LETTERS "f:m:r:s:c:p:P:d:D:C:T:t:LlvVh"

static const struct option options[] =
{
    { "config",       required_argument, NULL, 'f' },
    { "model",        required_argument, NULL, 'm' },
    { "rig-file",     required_argument, NULL, 'r' },
    { "serial-speed", required_argument, NULL, 's' },
    { "civaddr",      required_argument, NULL, 'c' },
    { "ptt-file",     required_argument, NULL, 'p' },
    { "ptt-type",     required_argument, NULL, 'P' },
    { "dcd-file",     required_argument, NULL, 'd' },
    { "dcd-type",     required_argument, NULL, 'D' },
    { "set-conf",     required_argument, NULL, 'C' },
    { "show-conf",    no_argument,       NULL, 'L' },
    { "audio",        required_argument, NULL, OPT_AUDIO },
    { "audio-in",     required_argument, NULL, OPT_AUDIO_IN },
    { "audio-out",    required_argument, NULL, OPT_AUDIO_OUT },
    { "list-audio",   no_argument,       NULL, OPT_LIST_AUDIO },
    { "tx-modes",     required_argument, NULL, OPT_TX_MODES },
    { "listen-addr",  required_argument, NULL, 'T' },
    { "port",         required_argument, NULL, 't' },
    { "list",         no_argument,       NULL, 'l' },
    { "verbose",      no_argument,       NULL, 'v' },
    { "version",      no_argument,       NULL, 'V' },
    { "help",         no_argument,       NULL, 'h' },
    { NULL, 0, NULL, 0 }
};

static void usage(void)
{
    printf("tcid serves TCI 2.1 for a radio supported by Hamlib.\n\n"
           "Usage: tcid -m MODEL [-r DEVICE] [-s SPEED] [options]\n"
           "       tcid -f FILE [options]\n\n"
           "  -f, --config FILE        read settings from FILE\n"
           "  -m, --model NUMBER       Hamlib model number\n"
           "  -r, --rig-file DEVICE    serial port or host:port of the radio\n"
           "  -s, --serial-speed BAUD  serial port speed\n"
           "  -c, --civaddr ID         CI-V address (Icom)\n"
           "  -p, --ptt-file DEVICE    separate port for PTT\n"
           "  -P, --ptt-type TYPE      how to key: RIG, RTS, DTR, CM108...\n"
           "  -d, --dcd-file DEVICE    separate port for squelch (DCD)\n"
           "  -D, --dcd-type TYPE      how to read it: RIG, DSR, CTS...\n"
           "  -C, --set-conf NAME=VAL  any other Hamlib setting (repeatable)\n"
           "  -L, --show-conf          list the Hamlib settings of the model\n"
           "      --audio NAME         the radio's sound device, in and out\n"
           "      --audio-in NAME      only the one to receive from\n"
           "      --audio-out NAME     only the one to transmit to\n"
           "      --list-audio         list the sound devices\n"
           "      --tx-modes WHICH     \"data\" or \"any\": when a program's "
           "audio may go out\n"
           "  -T, --listen-addr ADDR   \"local\" (default), \"all\", or one "
           "address\n"
           "  -t, --port NUMBER        TCP port (default 50002)\n"
           "  -l, --list               list the Hamlib models\n"
           "  -v, --verbose            log every command; twice adds Hamlib's "
           "log\n"
           "  -V, --version            show the version\n"
           "  -h, --help               show this help\n\n"
           "tcid has no login: any program that can connect can transmit.\n");
}

static int print_model(const struct rig_caps *caps, rig_ptr_t data)
{
    (void) data;
    printf("%6u  %-22s %-24s %s\n", (unsigned) caps->rig_model,
           caps->mfg_name, caps->model_name, rig_strstatus(caps->status));
    return 1;
}

static int print_setting(const struct confparams *p, rig_ptr_t data)
{
    char value[256] = "";

    rig_get_conf2(data, p->token, value, sizeof(value));
    printf("%s: \"%s\"\n    %s\n", p->name, value, p->tooltip ? p->tooltip : "");
    return 1;
}

/* As they are with the options and the settings file applied. */
static int show_settings(const struct radio_config *cfg)
{
    char err[512];
    RIG *rig = radio_make_rig(cfg, err, sizeof(err));

    if (!rig)
    {
        log_msg(LOG_ERROR, "%s", err);
        return 2;
    }

    rig_token_foreach(rig, print_setting, rig);
    rig_cleanup(rig);
    return 0;
}

static void on_signal(int sig)
{
    (void) sig;
    server_stop();
}

#ifdef _WIN32
#define FAREWELL_MS 4500        /* Windows ends the program after 5 s */

/* Ctrl-C, but also the window being closed, a logoff and a shutdown: Windows
 * ends the program as soon as this returns, and the radio may be on the
 * air. */
static BOOL WINAPI on_console(DWORD what)
{
    server_stop();

    if (what != CTRL_C_EVENT && what != CTRL_BREAK_EVENT)
    {
        Sleep(FAREWELL_MS);     /* main() ends the program before that */
    }

    return TRUE;
}
#endif

int main(int argc, char *argv[])
{
    static struct config cfg;
    const char *key;
    char err[512];
    char setting[300];
    const char *value;
    bool for_radio;
    bool show = false;
    int verbose = 0;
    int c;

    config_defaults(&cfg);
    rig_set_debug(RIG_DEBUG_NONE);

    /* The file first, so that options override it wherever they stand. */
    while ((c = getopt_long(argc, argv, LETTERS, options, NULL))
            != -1)
    {
        if (c == '?')
        {
            return 2;
        }

        if (c == 'f' && !config_read(&cfg, optarg, err, sizeof(err)))
        {
            log_msg(LOG_ERROR, "%s", err);
            return 2;
        }
    }

    if (optind < argc)
    {
        log_msg(LOG_ERROR, "unexpected argument \"%s\"", argv[optind]);
        return 2;
    }

    optind = 1;

    while ((c = getopt_long(argc, argv, LETTERS, options, NULL))
            != -1)
    {
        const char *hamlib = NULL;

        for_radio = true;

        switch (c)
        {
        case 'c':
            hamlib = "civaddr";
            break;

        case 'p':
            hamlib = "ptt_pathname";
            break;

        case 'P':
            hamlib = "ptt_type";
            break;

        case 'd':
            hamlib = "dcd_pathname";
            break;

        case 'D':
            hamlib = "dcd_type";
            break;

        case OPT_AUDIO:
            key = "audio";
            break;

        case OPT_AUDIO_IN:
            key = "audio_in";
            break;

        case OPT_AUDIO_OUT:
            key = "audio_out";
            break;

        case OPT_TX_MODES:
            key = "tx_modes";
            break;

        case OPT_LIST_AUDIO:
            sound_list(stdout);
            return 0;

        case 'L':
            show = true;
            continue;

        case 'm':
            key = "model";
            break;

        case 'r':
            key = "device";
            break;

        case 's':
            key = "speed";
            break;

        case 'C':
            key = "hamlib";
            break;

        case 'T':
            key = "listen";
            for_radio = false;
            break;

        case 't':
            key = "port";
            for_radio = false;
            break;

        case 'l':
            rig_load_all_backends();
            printf(" Model  Manufacturer           Name                     "
                   "Status\n");
            rig_list_foreach(print_model, NULL);
            return 0;

        case 'v':
            verbose++;
            continue;

        case 'V':
            printf("tcid %s, %s\n", TCID_VERSION, hamlib_version2);
            return 0;

        case 'h':
            usage();
            return 0;

        default:
            continue;
        }

        value = optarg;

        if (hamlib)
        {
            key = "hamlib";
            snprintf(setting, sizeof(setting), "%s=%s", hamlib, optarg);
            value = setting;
        }

        if (!config_set(&cfg, for_radio ? config_first_radio(&cfg) : NULL, key,
                        value, err, sizeof(err)))
        {
            log_msg(LOG_ERROR, "%s", err);
            return 2;
        }
    }

    if (!config_check(&cfg, err, sizeof(err)))
    {
        log_msg(LOG_ERROR, "%s", err);
        return 2;
    }

    if (show)
    {
        return show_settings(&cfg.radio[0]);
    }

    if (verbose)
    {
        log_threshold = LOG_DEBUG;
    }

    if (verbose > 1)
    {
        rig_set_debug(RIG_DEBUG_VERBOSE);
    }

#ifdef _WIN32
    SetConsoleCtrlHandler(on_console, TRUE);
#else
    signal(SIGINT, on_signal);
#endif
    signal(SIGTERM, on_signal);
#ifdef SIGHUP
    signal(SIGHUP, on_signal);
#endif
#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN);
#endif

    if (!net_start())
    {
        log_msg(LOG_ERROR, "no network");
        return 1;
    }

    return server_run(&cfg) ? 0 : 1;
}
