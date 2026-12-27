/*
 * radio.h - one radio: its thread is the only user of its Hamlib handle
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TCID_RADIO_H
#define TCID_RADIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <hamlib/rig.h>

#include "config.h"
#include "state.h"

/* What the radio can do, as far as its driver knows. Connecting to the radio
 * can change that: see EV_INFO. */
struct radio_info
{
    char name[64];
    int64_t min_hz;
    int64_t max_hz;
    rmode_t modes;
    bool can_tx;
    bool can_cw_text;
    bool can_tune_power;        /* its power can be changed and put back */
    int channels;               /* 2 when both VFOs can be used directly */
    bool can_set[P_COUNT];
    bool can_get[P_COUNT];
};

enum req_kind
{
    REQ_SET,                    /* param = a, b */
    REQ_KEY,                    /* a = audio comes from the computer; b = power in
                                 * percent until the unkey, or -1 */
    REQ_TUNE_POWER,             /* a = new power for a REQ_KEY that set one */
    REQ_UNKEY,                  /* goes ahead of everything else */
    REQ_CW_SEND,                /* text */
    REQ_CW_STOP
};

#define CW_TEXT_MAX 512

struct radio_req
{
    enum req_kind kind;
    enum param param;
    int64_t a;
    int64_t b;
    unsigned client;            /* who asked, 0 = tcid itself */
    char text[CW_TEXT_MAX];
};

enum event_kind
{
    EV_DONE,                    /* a request was carried out, or failed */
    EV_RADIO_OFF,               /* the radio stopped transmitting by itself */
    EV_INFO                     /* connected: read radio_get_info() again */
};

struct radio_event
{
    enum event_kind kind;
    enum req_kind req;
    enum param param;
    unsigned client;
    bool ok;
};

struct radio;

/* A Hamlib handle with the settings applied, not opened. NULL, with a reason
 * in `err`, if Hamlib doesn't know the model or a setting. */
RIG *radio_make_rig(const struct radio_config *cfg, char *err, size_t errlen);

/* `notify` is called on the radio's thread when there is an event to
 * collect. NULL, with a reason in `err`, if Hamlib doesn't know the model or
 * a setting. */
struct radio *radio_create(const struct radio_config *cfg,
                           void (*notify)(void *), void *arg,
                           char *err, size_t errlen);

/* For a radio whose audio, or whose real transmit state, comes another way
 * than through Hamlib. Called on the radio's thread; any may be NULL. */
struct radio_hooks
{
    void *arg;
    /* Keys and unkeys, in place of Hamlib. An unkey that isn't confirmed goes
     * out through Hamlib as well. */
    bool (*key)(void *arg, bool on);
    /* Makes the radio take the computer's audio. It isn't keyed if false. */
    bool (*prepare)(void *arg);
    void (*over)(void *arg);    /* off the air again, or never on it */
    /* False if not known. */
    bool (*on_air)(void *arg, bool *on);
};

/* Before radio_start(). */
void radio_set_hooks(struct radio *r, const struct radio_hooks *hooks);
bool radio_start(struct radio *r);
/* Unkeys the radio if tcid keyed it, then closes it. */
void radio_destroy(struct radio *r);

void radio_get_info(struct radio *r, struct radio_info *info);
struct rstate *radio_state(struct radio *r);

/* False if the queue is full. An unkey always fits. */
bool radio_submit(struct radio *r, const struct radio_req *req);
bool radio_next_event(struct radio *r, struct radio_event *ev);

#endif
