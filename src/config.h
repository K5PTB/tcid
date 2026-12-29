/*
 * config.h - tcid's settings
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TCID_CONFIG_H
#define TCID_CONFIG_H

#include <stdbool.h>
#include <stddef.h>

/* The design allows several radios. Until they are tested, one is accepted:
 * see config_check(). */
#define MAX_RADIOS       8
#define MAX_RADIOS_NOW   1
#define MAX_CONF         16

enum tx_modes
{
    TX_MODES_AUTO,              /* data modes only, if it looks like DAX */
    TX_MODES_DATA,
    TX_MODES_ANY
};

struct radio_config
{
    int model;                  /* Hamlib model number, 0 = not set */
    char device[256];
    int speed;                  /* 0 = the driver's default */
    int poll_ms;
    char audio_in[256];         /* sound devices, "" = none */
    char audio_out[256];
    enum tx_modes tx_modes;     /* in which a program's audio may go out */
    int n_conf;                 /* other Hamlib settings, "name=value" */
    char conf[MAX_CONF][128];
};

struct config
{
    char listen[128];           /* "local", "all" or an address */
    int port;
    int link_timeout_s;
    int tune_limit_s;
    char allow_origin[256];     /* host names, separated by commas */
    int n_radios;
    struct radio_config radio[MAX_RADIOS];
};

void config_defaults(struct config *c);
/* The radio options on the command line apply to: the first, added if
 * there is none. */
struct radio_config *config_first_radio(struct config *c);
struct radio_config *config_add_radio(struct config *c);

/* These return false and explain themselves in `err`. */
bool config_set(struct config *c, struct radio_config *r, const char *key,
                const char *value, char *err, size_t errlen);
bool config_read(struct config *c, const char *path, char *err, size_t errlen);
bool config_check(const struct config *c, char *err, size_t errlen);

#endif
