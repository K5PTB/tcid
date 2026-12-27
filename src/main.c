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
#include "server.h"
#include "util.h"

#ifndef TCID_VERSION
#define TCID_VERSION "0.0"
#endif

static const struct option options[] =
{
    { "config",       required_argument, NULL, 'f' },
    { "model",        required_argument, NULL, 'm' },
    { "rig-file",     required_argument, NULL, 'r' },
    { "serial-speed", required_argument, NULL, 's' },
    { "set-conf",     required_argument, NULL, 'C' },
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
           "  -C, --set-conf NAME=VAL  any other Hamlib setting (repeatable)\n"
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

static void on_signal(int sig)
{
    (void) sig;
    server_stop();
}

int main(int argc, char *argv[])
{
    static struct config cfg;
    const char *key;
    char err[512];
    bool for_radio;
    int verbose = 0;
    int c;

    config_defaults(&cfg);
    rig_set_debug(RIG_DEBUG_NONE);

    /* The file first, so that options override it wherever they stand. */
    while ((c = getopt_long(argc, argv, "f:m:r:s:C:T:t:lvVh", options, NULL))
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

    while ((c = getopt_long(argc, argv, "f:m:r:s:C:T:t:lvVh", options, NULL))
            != -1)
    {
        for_radio = true;

        switch (c)
        {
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

        if (!config_set(&cfg, for_radio ? config_first_radio(&cfg) : NULL, key,
                        optarg, err, sizeof(err)))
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

    if (verbose)
    {
        log_threshold = LOG_DEBUG;
    }

    if (verbose > 1)
    {
        rig_set_debug(RIG_DEBUG_VERBOSE);
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
#ifdef SIGHUP
    signal(SIGHUP, on_signal);
#endif
#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN);
#endif

    return server_run(&cfg) ? 0 : 1;
}
