/*
 * flex.h - a FlexRadio's own network audio, and its real transmit state
 *
 * Hamlib's SmartSDR driver sets the frequency and the mode and keys the
 * radio. This is a second connection beside it, for what that driver
 * doesn't do. It uses a slice some other program opened, as the driver does.
 *
 * The radio keeps transmit settings for every program that operates it. A
 * helper like tcid sees and uses a blank set (no power, the microphone) until
 * it is bound to the program whose slice it uses. Hamlib's driver never is, so
 * keying goes through here too.
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TCID_FLEX_H
#define TCID_FLEX_H

#include <stdbool.h>

#include "pipe.h"

/* The name of this "sound device" in the settings. */
#define SOUND_RADIO "radio"

struct flex;

/* The slice Hamlib's model number stands for, or -1 if it isn't one of the
 * SmartSDR models. */
int flex_slice(int model);

/* `device` is what Hamlib gets: the radio's address. Without `in` and `out`
 * it only watches the transmit state. */
struct flex *flex_create(const char *device, int slice, bool in, bool out,
                         void (*notify)(void *), void *arg);
/* Leaves the radio's settings as they were found. */
void flex_destroy(struct flex *f);

struct pipe *flex_pipe(struct flex *f);
bool flex_can_send(struct flex *f);

/* For struct radio_hooks; `f` is the struct flex. */
bool flex_key(void *f, bool on);
bool flex_prepare(void *f);
void flex_over(void *f);
bool flex_on_air(void *f, bool *on);

#endif
