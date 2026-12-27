/*
 * map.h - conversions between TCI's units and names and Hamlib's
 *
 * Where TCI leaves a choice open, these follow AetherSDR.
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TCID_MAP_H
#define TCID_MAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <hamlib/rig.h>

enum tci_agc
{
    AGC_OFF,
    AGC_NORMAL,
    AGC_FAST
};

/* The TCI name of a mode: AetherSDR's name where it has one, otherwise
 * Hamlib's own in lower case. */
void map_mode_name(rmode_t mode, char *out, size_t size);

/* The mode a TCI name means on a radio offering `modes`, or RIG_MODE_NONE. */
rmode_t map_mode_find(const char *name, rmode_t modes);

/* "usb,lsb,cw,..." for the modes a radio offers, each name once. */
void map_mode_list(rmode_t modes, char *out, size_t size);

bool map_mode_is_cw(rmode_t mode);
bool map_mode_is_data(rmode_t mode);

/* Hamlib reports only a filter width, so the edges follow from the mode. */
void map_filter_edges(rmode_t mode, int width, int *low, int *high);

/* TCI volumes are -60..0 dB, -60 being silence. */
int map_db_from_percent(int percent);
int map_percent_from_db(double db);

const char *map_agc_name(int agc);
bool map_agc_find(const char *name, int *agc);
int map_agc_from_hamlib(int level);
/* The best Hamlib level for a TCI mode. `count` 0 means any level will do.
 * False if the radio has none that fits. */
bool map_agc_to_hamlib(int agc, const enum agc_level_e *levels, int count,
                       int *level);

/* Hamlib's signal strength is dB relative to S9. */
int map_dbm_from_s9(int db_over_s9, int64_t hz);

#endif
