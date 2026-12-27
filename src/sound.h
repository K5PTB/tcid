/*
 * sound.h - one radio's sound devices, usually its USB sound card
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TCID_SOUND_H
#define TCID_SOUND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "pipe.h"

/* The simulated device: a 1000 Hz tone comes in, and what goes out is only
 * measured. The second one runs at 24 kHz, like a DAX device. */
#define SOUND_DUMMY "dummy"
#define SOUND_DUMMY_24 "dummy24"

struct sound;

/* `in` is the device the radio's audio comes from, `out` the one that goes to
 * its transmitter. Either may be empty. Opens them in the background, and
 * again whenever they come back. `notify` is called on another thread when
 * there is something to do. */
struct sound *sound_create(const char *in, const char *out,
                           void (*notify)(void *), void *arg);
void sound_destroy(struct sound *s);

/* Is the output working right now? */
bool sound_can_send(struct sound *s);
/* Does this name belong to a DAX device, of SmartSDR or AetherSDR? */
bool sound_is_dax(const char *name);

/* The samples to and from it. */
struct pipe *sound_pipe(struct sound *s);

/* Which of `n` names `wanted` means: the one it is, or the only one it is
 * part of, whatever the case. -1 if none, -2 if several. */
int sound_match(const char *wanted, const char *const names[], int n);

void sound_list(FILE *to);

#endif
