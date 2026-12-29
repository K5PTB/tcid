/*
 * radio.c - one radio: its thread is the only user of its Hamlib handle
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "net.h"
#include "radio.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

/* Hamlib 4.6 has this in rig.h. */
#if __has_include(<hamlib/rig_state.h>)
#include <hamlib/rig_state.h>
#endif

#include "map.h"
#include "tci.h"
#include "util.h"

#define QUEUE_LEN          64
#define EVENT_LEN          256
#define UNKEY_RETRY_MS     100
#define UNKEY_PATIENCE_MS  500
#define SLOW_UNKEY_MS      300     /* worth a word in the log */
#define PTT_SETTLE_MS      2000 /* some radios report PTT late */
#define PTT_OFF_READS      2    /* one "off" can be a slip */
#define LOST_AFTER         3    /* link errors in a row */
#define REOPEN_MIN_MS      1000
#define REOPEN_MAX_MS      10000
#define STOP_UNKEY_MS      3000
#define SLOW_PER_CYCLE     2
#define REQS_PER_POLL      5
#define DIAL_MS            1500 /* how long a dial counts as moving */
#define POWER_NEAR         0.03f    /* radios round their power setting */
#define MODEL_SMARTSDR_CAT 2036 /* RIG_MODEL_F6K */
#define IF_CACHE_MS        550     /* Hamlib's, and a little */
#define REFUSALS           3    /* before a setting is taken as missing */

enum step
{
    /* Every cycle. Split too: programs decide by it whether to transmit. */
    S_PTT, S_FREQ, S_MODE, S_SPLIT, S_METERS,
    S_VFO, S_FREQ_B, S_RIT, S_XIT, S_LOCK, S_DRIVE, S_AGC, S_NB,
    S_NR, S_ANF, S_APF, S_NF, S_SQL, S_AF, S_MUTE, S_MON, S_MON_LEVEL,
    S_KEYSPD, S_RIT_ON, S_XIT_ON,               /* in turn */
    S_COUNT
};

#define S_FIRST_SLOW S_VFO

struct radio
{
    struct radio_config cfg;
    struct radio_info info;     /* the thread's own */
    struct rstate state;
    void (*notify)(void *);
    void *notify_arg;

    pthread_t thread;
    bool started;

    pthread_mutex_t lock;       /* the queue, the events and the flags */
    pthread_cond_t wake;
    struct radio_req queue[QUEUE_LEN];
    int q_len;
    struct radio_event events[EVENT_LEN];
    int ev_head;
    int ev_len;
    bool stopping;
    bool want_unkey;
    struct radio_info shared_info;
    unsigned unkey_client;
    int64_t unkey_asked_at;     /* 0 = nobody is waiting for one */

    /* The rest belongs to the thread. */
    RIG *rig;
    bool open;
    vfo_t vfo;                  /* the VFO in use */
    bool keyed;                 /* tcid keyed it and hasn't confirmed an unkey */
    bool cw_sending;
    bool ptt_answered;          /* it has said whether it is transmitting */
    int64_t keyed_at;
    int64_t on_air_since;       /* whoever keyed it; 0 = receiving */
    bool keyed_seen;            /* the radio has said so since then */
    int off_reads;              /* and this often in a row that it isn't */
    int64_t unkey_retry_at;
    int64_t unkey_logged_at;
    int64_t unkey_from;         /* the first try, 0 = none going on */
    int64_t reopen_at;
    int reopen_ms;
    int link_errors;
    int64_t cycle_at;
    int step;                   /* place in the cycle */
    int slow;                   /* next of the slow steps */
    bool answered[P_COUNT];     /* the radio has reported this one */
    int refused[P_COUNT];
    rmode_t filter_works;       /* modes in which a filter change was real */
    rmode_t filter_fixed;       /* modes in which it was not */
    bool first_pass;            /* reading everything once, without pauses */
    int reqs_since_poll;
    int64_t dial_until;         /* the operator is turning the dial */
    bool dial_turn;             /* the frequency is next */
    struct radio_hooks hooks;
    bool prepared;              /* hooks.over() is still to come */
    bool power_lent;            /* `own_power` must be put back */
    float own_power;
    int64_t last_rit;
    int64_t last_xit;
};

/* ---- what the driver offers ---- */

static bool has_vfo(vfo_t mask, vfo_t vfo)
{
    return (mask & vfo) == vfo;
}

static vfo_t other_vfo(vfo_t vfo)
{
    switch (vfo)
    {
    case RIG_VFO_B:
        return RIG_VFO_A;

    case RIG_VFO_MAIN:
        return RIG_VFO_SUB;

    case RIG_VFO_SUB:
        return RIG_VFO_MAIN;

    default:
        return RIG_VFO_B;
    }
}

static void read_ranges(struct radio_info *info, const struct rig_state *rs)
{
    const freq_range_t *list = rs->rx_range_list;
    int i;

    for (i = 0; i < HAMLIB_FRQRANGESIZ && !RIG_IS_FRNG_END(list[i]); i++)
    {
        if (!info->max_hz || (int64_t) list[i].startf < info->min_hz)
        {
            info->min_hz = (int64_t) list[i].startf;
        }

        if ((int64_t) list[i].endf > info->max_hz)
        {
            info->max_hz = (int64_t) list[i].endf;
        }

        info->modes |= list[i].modes;
    }

    info->can_tx = !RIG_IS_FRNG_END(rs->tx_range_list[0]);
}

static void read_func(struct radio *r, enum param p, setting_t func)
{
    r->info.can_get[p] = rig_has_get_func(r->rig, func) != 0;
    r->info.can_set[p] = rig_has_set_func(r->rig, func) != 0;
}

static void read_level(struct radio *r, enum param p, setting_t level)
{
    r->info.can_get[p] = rig_has_get_level(r->rig, level) != 0;
    r->info.can_set[p] = rig_has_set_level(r->rig, level) != 0;
}

/* What the radio can do. Some drivers only find out while connecting. */
/* In many of its Kenwood drivers Hamlib (4.6 and 4.7) finds the range of the
 * power setting by changing it to 0, to 255 and to 0 again, and leaves it
 * there: reading the power turns it off. These have been seen not to. */
static bool power_is_safe_to_read(int model)
{
    static const int safe[] =
    {
        2004, 2010, 2016,       /* TS-570D, TS-870S, TS-570S */
        2028, 2031, 2037, 2041, /* TS-480, TS-590S, TS-590SG, TS-890S */
        2036, 2048, 2054,       /* SmartSDR CAT, PowerSDR, Thetis */
        2040, 2050,             /* PiHPSDR, TX-500 */
    };
    size_t i;

    for (i = 0; i < sizeof(safe) / sizeof(safe[0]); i++)
    {
        if (safe[i] == model)
        {
            return true;
        }
    }

    return RIG_BACKEND_NUM(model) != RIG_KENWOOD;
}

static void read_info(struct radio *r)
{
    const struct rig_caps *caps = r->rig->caps;
    struct radio_info *info = &r->info;
    const struct rig_state *rs = &r->rig->state;
    vfo_t vfos = (vfo_t) rs->vfo_list;

    memset(info, 0, sizeof(*info));
    tci_clean(info->name, sizeof(info->name), caps->model_name);
    read_ranges(info, rs);

    /* Hamlib's own dummies key without having a PTT type. */
    if (rs->pttport.type.ptt == RIG_PTT_NONE && !caps->set_ptt)
    {
        info->can_tx = false;
    }

    info->channels = 1;

    if ((caps->targetable_vfo & RIG_TARGETABLE_FREQ)
            && ((has_vfo(vfos, RIG_VFO_A) && has_vfo(vfos, RIG_VFO_B))
                || (has_vfo(vfos, RIG_VFO_MAIN)
                    && has_vfo(vfos, RIG_VFO_SUB))))
    {
        info->channels = 2;
    }

    info->can_get[P_FREQ] = caps->get_freq != NULL;
    info->can_set[P_FREQ] = caps->set_freq != NULL;
    info->can_get[P_FREQ_B] = info->channels == 2 && caps->get_freq;
    info->can_set[P_FREQ_B] = info->channels == 2 && caps->set_freq;
    info->can_get[P_MODE] = info->can_get[P_FILTER] = caps->get_mode != NULL;
    info->can_set[P_MODE] = info->can_set[P_FILTER] = caps->set_mode != NULL;
    info->can_get[P_SPLIT] = caps->get_split_vfo != NULL;
    info->can_set[P_SPLIT] = info->channels == 2 && caps->set_split_vfo;
    info->can_get[P_TRX] = caps->get_ptt != NULL;
    info->can_set[P_TRX] = info->can_tx;

    info->can_get[P_RIT] = caps->get_rit != NULL;
    info->can_set[P_RIT] = caps->set_rit != NULL;
    info->can_get[P_XIT] = caps->get_xit != NULL;
    info->can_set[P_XIT] = caps->set_xit != NULL;
    read_func(r, P_RIT_ON, RIG_FUNC_RIT);
    read_func(r, P_XIT_ON, RIG_FUNC_XIT);

    read_func(r, P_LOCK, RIG_FUNC_LOCK);
    read_func(r, P_NB, RIG_FUNC_NB);
    read_func(r, P_NR, RIG_FUNC_NR);
    read_func(r, P_ANF, RIG_FUNC_ANF);
    read_func(r, P_APF, RIG_FUNC_APF);
    read_func(r, P_NF, RIG_FUNC_MN);
    read_func(r, P_SQL, RIG_FUNC_SQL);
    read_func(r, P_MUTE, RIG_FUNC_MUTE);
    read_func(r, P_MON, RIG_FUNC_MON);
    read_level(r, P_DRIVE, RIG_LEVEL_RFPOWER);
    info->can_get[P_DRIVE] = info->can_get[P_DRIVE]
                             && power_is_safe_to_read(r->cfg.model);
    read_level(r, P_AGC, RIG_LEVEL_AGC);
    read_level(r, P_AF, RIG_LEVEL_AF);
    read_level(r, P_MON_LEVEL, RIG_LEVEL_MONITOR_GAIN);
    read_level(r, P_KEYSPD, RIG_LEVEL_KEYSPD);
    read_level(r, P_SMETER, RIG_LEVEL_STRENGTH);
    read_level(r, P_TX_POWER, RIG_LEVEL_RFPOWER_METER_WATTS);
    read_level(r, P_SWR, RIG_LEVEL_SWR);

    info->can_cw_text = info->can_tx && caps->send_morse != NULL;
    info->can_tune_power = info->can_tx && info->can_get[P_DRIVE]
                           && info->can_set[P_DRIVE];

    pthread_mutex_lock(&r->lock);
    r->shared_info = *info;
    pthread_mutex_unlock(&r->lock);
}

/* A radio without a separate RIT switch has RIT on when its offset isn't 0. */
static bool rit_by_offset(const struct radio *r, enum param on)
{
    enum param offset = on == P_RIT_ON ? P_RIT : P_XIT;

    return !r->info.can_set[on] && r->info.can_set[offset];
}

static bool renew_handle(struct radio *r);

/* ---- queue and events ---- */

static void post(struct radio *r, const struct radio_event *ev)
{
    pthread_mutex_lock(&r->lock);

    if (r->ev_len < EVENT_LEN)
    {
        r->events[(r->ev_head + r->ev_len) % EVENT_LEN] = *ev;
        r->ev_len++;
    }
    else
    {
        log_msg(LOG_ERROR, "%s: event queue full", r->info.name);
    }

    pthread_mutex_unlock(&r->lock);

    if (r->notify)
    {
        r->notify(r->notify_arg);
    }
}

static void post_done(struct radio *r, enum req_kind kind, enum param p,
                      unsigned client, bool ok)
{
    struct radio_event ev = { EV_DONE, kind, p, client, ok };

    post(r, &ev);
}

bool radio_next_event(struct radio *r, struct radio_event *ev)
{
    bool found = false;

    pthread_mutex_lock(&r->lock);

    if (r->ev_len > 0)
    {
        *ev = r->events[r->ev_head];
        r->ev_head = (r->ev_head + 1) % EVENT_LEN;
        r->ev_len--;
        found = true;
    }

    pthread_mutex_unlock(&r->lock);
    return found;
}

static void drop_request(struct radio *r, int i)
{
    memmove(&r->queue[i], &r->queue[i + 1],
            (size_t)(r->q_len - i - 1) * sizeof(r->queue[0]));
    r->q_len--;
}

/* The lock is held. Client 0 is tcid itself. */
static void ask_unkey(struct radio *r, unsigned client)
{
    r->want_unkey = true;
    r->unkey_client = client;

    if (!r->unkey_asked_at)
    {
        r->unkey_asked_at = now_ms();
    }
}

bool radio_submit(struct radio *r, const struct radio_req *req)
{
    bool ok = true;
    int i;

    pthread_mutex_lock(&r->lock);

    if (req->kind == REQ_UNKEY || req->kind == REQ_CW_STOP)
    {
        /* Nothing asked for earlier may start a transmission after this. */
        for (i = r->q_len - 1; i >= 0; i--)
        {
            if (r->queue[i].kind == REQ_CW_SEND
                    || (r->queue[i].kind == REQ_KEY
                        && req->kind == REQ_UNKEY))
            {
                drop_request(r, i);
            }
        }
    }

    if (req->kind == REQ_UNKEY)
    {
        ask_unkey(r, req->client);
    }
    else
    {
        if (req->kind == REQ_SET)
        {
            /* While a knob turns only its latest position matters. */
            for (i = r->q_len - 1; i >= 0; i--)
            {
                if (r->queue[i].kind != REQ_SET)
                {
                    break;
                }

                if (r->queue[i].param == req->param
                        && r->queue[i].client == req->client)
                {
                    drop_request(r, i);
                    break;
                }
            }
        }

        if (r->q_len < QUEUE_LEN)
        {
            r->queue[r->q_len++] = *req;
        }
        else
        {
            ok = false;
        }
    }

    pthread_cond_signal(&r->wake);
    pthread_mutex_unlock(&r->lock);

    /* Always logged: what happened to a transmission must not be a guess. */
    if (req->kind == REQ_KEY || (req->kind == REQ_UNKEY && req->client))
    {
        log_msg(LOG_INFO, "client %u asks to %s transmitting", req->client,
                req->kind == REQ_KEY ? "start" : "stop");
    }

    return ok;
}

/* ---- talking to the radio ---- */

/* Some drivers (4.7.2, smartsdr.c) report success even when the connection
 * to a networked radio is gone, so tcid looks at the connection itself. */
static bool connection_lost(struct radio *r)
{
    return r->rig->state.rigport.type.rig == RIG_PORT_NETWORK
           && net_is_closed(r->rig->state.rigport.fd);
}

/* Makes the system notice within about 15 seconds that the other end of a
 * connection has vanished without a word. */
static void watch_connection(struct radio *r)
{
    if (r->rig->state.rigport.type.rig == RIG_PORT_NETWORK)
    {
        net_tune(r->rig->state.rigport.fd);
    }
}

/* The driver has the call, but this radio, or the way it is connected,
 * doesn't support it. */
static bool never_works(int rc)
{
    return rc == -RIG_ENAVAIL || rc == -RIG_ENIMPL;
}

/* Hamlib's text for an error, without its log and its line end. */
static const char *reason(int rc)
{
    static _Thread_local char text[80];

    snprintf(text, sizeof(text), "%s", rigerror2(rc));
    text[strcspn(text, "\r\n")] = '\0';
    return text;
}

/* Notes whether the link still works, and says whether the call did. */
static bool worked(struct radio *r, int rc, const char *what)
{
    if (rc == RIG_OK)
    {
        r->link_errors = 0;
        return true;
    }

    if (rc == -RIG_EIO || rc == -RIG_ETIMEOUT)
    {
        r->link_errors++;
    }

    log_msg(LOG_DEBUG, "%s: %s: %.60s", r->info.name, what, reason(rc));
    return false;
}

/* As worked(), for reading `p`. A driver covers a family of radios, and may
 * list settings this one refuses every time. Those are not asked again. */
static void only_vfo_a(struct radio *r)
{
    r->info.channels = 1;
    r->info.can_get[P_FREQ_B] = r->info.can_set[P_FREQ_B] = false;
    r->info.can_set[P_SPLIT] = false;
}

static bool got(struct radio *r, enum param p, int rc, const char *what)
{
    struct radio_event found = { EV_INFO, REQ_SET, P_FREQ, 0, true };

    if (rc == RIG_OK)
    {
        r->answered[p] = true;
    }
    else if ((never_works(rc) || rc == -RIG_ERJCTED) && !r->answered[p]
             && ++r->refused[p] >= REFUSALS)
    {
        log_msg(LOG_DEBUG, "%s: has no %s", r->info.name, what);
        r->info.can_get[p] = false;

        if (p == P_FREQ_B)
        {
            /* A port that controls one VFO, whatever the driver says. */
            only_vfo_a(r);
        }

        pthread_mutex_lock(&r->lock);
        r->shared_info = r->info;
        pthread_mutex_unlock(&r->lock);
        post(r, &found);
    }

    return worked(r, rc, what);
}

static bool set_func(struct radio *r, setting_t func, bool on)
{
    return worked(r, rig_set_func(r->rig, RIG_VFO_CURR, func, on),
                  rig_strfunc(func));
}

static bool get_func(struct radio *r, enum param p, setting_t func)
{
    int on = 0;

    if (!r->info.can_get[p]
            || !got(r, p, rig_get_func(r->rig, RIG_VFO_CURR, func, &on),
                    rig_strfunc(func)))
    {
        return false;
    }

    rstate_set(&r->state, p, on != 0, 0);
    return true;
}

static bool set_level(struct radio *r, setting_t level, value_t val)
{
    return worked(r, rig_set_level(r->rig, RIG_VFO_CURR, level, val),
                  rig_strlevel(level));
}

static bool get_level(struct radio *r, enum param p, setting_t level,
                      value_t *val)
{
    memset(val, 0, sizeof(*val));
    return r->info.can_get[p]
           && got(r, p, rig_get_level(r->rig, RIG_VFO_CURR, level, val),
                  rig_strlevel(level));
}

static setting_t func_of(enum param p)
{
    switch (p)
    {
    case P_LOCK:
        return RIG_FUNC_LOCK;

    case P_NB:
        return RIG_FUNC_NB;

    case P_NR:
        return RIG_FUNC_NR;

    case P_ANF:
        return RIG_FUNC_ANF;

    case P_APF:
        return RIG_FUNC_APF;

    case P_NF:
        return RIG_FUNC_MN;

    case P_SQL:
        return RIG_FUNC_SQL;

    case P_MUTE:
        return RIG_FUNC_MUTE;

    case P_MON:
        return RIG_FUNC_MON;

    case P_RIT_ON:
        return RIG_FUNC_RIT;

    case P_XIT_ON:
        return RIG_FUNC_XIT;

    default:
        return RIG_FUNC_NONE;
    }
}

static void get_percent(struct radio *r, enum param p, setting_t level)
{
    value_t val;

    if (get_level(r, p, level, &val) && isfinite(val.f))
    {
        rstate_set(&r->state, p, lround(val.f * 100.0), 0);
    }
}

static void get_offset(struct radio *r, enum param p)
{
    bool rit = p == P_RIT;
    enum param on = rit ? P_RIT_ON : P_XIT_ON;
    shortfreq_t hz = 0;

    if (!r->info.can_get[p]
            || !got(r, p, rit ? rig_get_rit(r->rig, RIG_VFO_CURR, &hz)
                    : rig_get_xit(r->rig, RIG_VFO_CURR, &hz),
                    rit ? "RIT" : "XIT"))
    {
        return;
    }

    if (hz)
    {
        *(rit ? &r->last_rit : &r->last_xit) = hz;
    }

    rstate_set(&r->state, p, hz, 0);

    if (rit_by_offset(r, on))
    {
        rstate_set(&r->state, on, hz != 0, 0);
    }
}

static bool set_offset(struct radio *r, enum param p, int64_t hz)
{
    bool rit = p == P_RIT;

    return worked(r, rit ? rig_set_rit(r->rig, RIG_VFO_CURR, (shortfreq_t) hz)
                  : rig_set_xit(r->rig, RIG_VFO_CURR, (shortfreq_t) hz),
                  rit ? "set_rit" : "set_xit");
}

static void get_mode(struct radio *r)
{
    rmode_t mode = RIG_MODE_NONE;
    pbwidth_t width = 0;
    int low;
    int high;

    if (!r->info.can_get[P_MODE]
            || !worked(r, rig_get_mode(r->rig, RIG_VFO_CURR, &mode, &width),
                       "get_mode")
            || mode == RIG_MODE_NONE)
    {
        return;
    }

    rstate_set(&r->state, P_MODE, (int64_t) mode, 0);

    /* Hamlib says 0 when the driver doesn't know the width. */
    if (width > 0)
    {
        map_filter_edges(mode, (int) width, &low, &high);
        rstate_set(&r->state, P_FILTER, low, high);
    }
    else
    {
        rstate_forget(&r->state, P_FILTER);
    }
}

static void get_freq(struct radio *r, enum param p)
{
    freq_t hz = 0;
    vfo_t vfo = p == P_FREQ ? RIG_VFO_CURR : other_vfo(r->vfo);

    if (r->info.can_get[p]
            && got(r, p, rig_get_freq(r->rig, vfo, &hz), "get_freq") && hz > 0)
    {
        rstate_set(&r->state, p, llround(hz), 0);
    }
}

static void get_vfo(struct radio *r)
{
    vfo_t vfo = RIG_VFO_NONE;

    if (r->rig->caps->get_vfo
            && worked(r, rig_get_vfo(r->rig, &vfo), "get_vfo")
            && (vfo == RIG_VFO_A || vfo == RIG_VFO_B || vfo == RIG_VFO_MAIN
                || vfo == RIG_VFO_SUB))
    {
        r->vfo = vfo;
    }
}

static void get_split(struct radio *r)
{
    split_t split = RIG_SPLIT_OFF;
    vfo_t tx = RIG_VFO_NONE;

    if (r->info.can_get[P_SPLIT]
            && got(r, P_SPLIT, rig_get_split_vfo(r->rig, RIG_VFO_CURR, &split,
                   &tx), "split"))
    {
        rstate_set(&r->state, P_SPLIT, split != RIG_SPLIT_OFF, 0);
    }
}

/* The last over's readings say nothing about the next. */
/* Sets the power and finds out whether that was true. What the radio reports
 * counts, not its answer to the command: OpenX6X00 obeys, but doesn't
 * acknowledge it, and others might acknowledge without obeying. */
static bool set_power(struct radio *r, float power)
{
    value_t val;

    memset(&val, 0, sizeof(val));
    val.f = power;
    set_level(r, RIG_LEVEL_RFPOWER, val);
    return get_level(r, P_DRIVE, RIG_LEVEL_RFPOWER, &val)
           && fabsf(val.f - power) <= POWER_NEAR;
}

/* Puts back the power a tune carrier replaced. False if it is still owed. */
static bool return_power(struct radio *r)
{
    if (!r->power_lent)
    {
        return true;
    }

    if (!set_power(r, r->own_power))
    {
        return false;
    }

    r->power_lent = false;
    return true;
}

static void tx_over(struct radio *r)
{
    if (r->prepared)
    {
        r->prepared = false;
        r->hooks.over(r->hooks.arg);
    }
}

static void forget_tx_meters(struct radio *r)
{
    rstate_forget(&r->state, P_TX_POWER);
    rstate_forget(&r->state, P_SWR);
}

/* Hamlib's Kenwood drivers answer from memory for half a second, and forget to
 * drop that when the radio is keyed or unkeyed. */
static int smartcat_get_ptt(struct radio *r, ptt_t *ptt)
{
    unsigned char answer[64] = "";
    unsigned char end = ';';
    int rc = rig_send_raw(r->rig, (const unsigned char *) "ZZTX;", 5, answer,
                          sizeof(answer) - 1, &end);

    if (rc < 0)
    {
        return rc;
    }

    if (strncmp((const char *) answer, "ZZTX", 4) != 0
            || (answer[4] != '0' && answer[4] != '1'))
    {
        return -RIG_EPROTO;
    }

    *ptt = answer[4] == '1' ? RIG_PTT_ON : RIG_PTT_OFF;
    return RIG_OK;
}

/* False if there was no answer. */
static bool read_ptt(struct radio *r, ptt_t *ptt)
{
    int rc;

    if (r->hooks.on_air)
    {
        bool on = false;
        bool known = r->hooks.on_air(r->hooks.arg, &on);

        *ptt = on ? RIG_PTT_ON : RIG_PTT_OFF;
        r->ptt_answered = r->ptt_answered || known;
        return known;
    }

    rc = r->cfg.model == MODEL_SMARTSDR_CAT ? smartcat_get_ptt(r, ptt)
         : rig_get_ptt(r->rig, RIG_VFO_CURR, ptt);

    if (rc == RIG_OK)
    {
        r->ptt_answered = true;
    }
    else if (never_works(rc) && !r->ptt_answered)
    {
        log_msg(LOG_INFO, "%s: can't tell whether it is transmitting; tcid "
                "relies on the commands it accepts", r->info.name);
        r->info.can_get[P_TRX] = false;
    }

    return worked(r, rc, "get_ptt");
}

static double on_air_s(const struct radio *r)
{
    return r->on_air_since ? (double)(now_ms() - r->on_air_since) / 1000.0
           : 0.0;
}

static void get_ptt(struct radio *r)
{
    ptt_t ptt = RIG_PTT_OFF;
    bool was = rstate_on(&r->state, P_TRX);

    if (!r->info.can_get[P_TRX] || !read_ptt(r, &ptt))
    {
        return;
    }

    if (ptt != RIG_PTT_OFF)
    {
        r->keyed_seen = r->keyed;
        r->off_reads = 0;
    }
    else if (r->keyed && !r->keyed_seen)
    {
        if (now_ms() - r->keyed_at >= PTT_SETTLE_MS)
        {
            struct radio_event ev = { EV_RADIO_OFF, REQ_UNKEY, P_TRX, 0, true };

            /* It may be on the air all the same, so not just forgotten. */
            log_msg(LOG_ERROR, "%s: the radio was keyed but never said that it "
                    "was transmitting; unkeying it", r->info.name);
            pthread_mutex_lock(&r->lock);
            ask_unkey(r, 0);
            pthread_mutex_unlock(&r->lock);
            post(r, &ev);
        }

        return;
    }
    else if (r->keyed && ++r->off_reads < PTT_OFF_READS)
    {
        return;
    }

    rstate_set(&r->state, P_TRX, ptt != RIG_PTT_OFF, 0);

    /* CW text keys and unkeys the radio with every word. */
    if (!was && ptt != RIG_PTT_OFF)
    {
        r->on_air_since = now_ms();

        if (!r->cw_sending)
        {
            log_msg(LOG_INFO, "%s: transmitting, but not keyed by tcid",
                    r->info.name);
        }
    }

    if (was && ptt == RIG_PTT_OFF)
    {
        struct radio_event ev = { EV_RADIO_OFF, REQ_UNKEY, P_TRX, 0, true };

        if (!r->cw_sending)
        {
            log_msg(LOG_INFO, "%s: receiving again after %.1f s, but not "
                    "unkeyed by tcid", r->info.name, on_air_s(r));
        }

        r->on_air_since = 0;

        r->keyed = false;
        forget_tx_meters(r);
        post(r, &ev);
        tx_over(r);
    }
}

static void get_meters(struct radio *r)
{
    value_t val;

    if (rstate_on(&r->state, P_TRX))
    {
        if (get_level(r, P_TX_POWER, RIG_LEVEL_RFPOWER_METER_WATTS, &val)
                && isfinite(val.f))
        {
            rstate_set(&r->state, P_TX_POWER, lround(val.f * 10.0), 0);
        }

        if (get_level(r, P_SWR, RIG_LEVEL_SWR, &val) && isfinite(val.f))
        {
            rstate_set(&r->state, P_SWR, lround(val.f * 100.0), 0);
        }
    }
    else if (get_level(r, P_SMETER, RIG_LEVEL_STRENGTH, &val))
    {
        struct pval hz = rstate_get(&r->state, P_FREQ);

        rstate_set(&r->state, P_SMETER,
                   map_dbm_from_s9(val.i, hz.known ? hz.a : 0), 0);
    }
}

/* Reads one parameter back into the state. */
static void refresh(struct radio *r, enum param p)
{
    value_t val;

    switch (p)
    {
    case P_FREQ:
    case P_FREQ_B:
        get_freq(r, p);
        break;

    case P_MODE:
    case P_FILTER:
        get_mode(r);
        break;

    case P_SPLIT:
        get_split(r);
        break;

    case P_RIT:
    case P_XIT:
        get_offset(r, p);
        break;

    case P_RIT_ON:
    case P_XIT_ON:
        if (rit_by_offset(r, p))
        {
            get_offset(r, p == P_RIT_ON ? P_RIT : P_XIT);
            break;
        }

        get_func(r, p, func_of(p));
        break;

    case P_DRIVE:
        /* The power of a tune carrier isn't this setting. */
        if (!r->power_lent)
        {
            get_percent(r, p, RIG_LEVEL_RFPOWER);
        }

        break;

    case P_AF:
        get_percent(r, p, RIG_LEVEL_AF);
        break;

    case P_MON_LEVEL:
        get_percent(r, p, RIG_LEVEL_MONITOR_GAIN);
        break;

    case P_AGC:
        if (get_level(r, p, RIG_LEVEL_AGC, &val))
        {
            rstate_set(&r->state, p, map_agc_from_hamlib(val.i), 0);
        }

        break;

    case P_KEYSPD:
        if (get_level(r, p, RIG_LEVEL_KEYSPD, &val) && val.i > 0)
        {
            rstate_set(&r->state, p, val.i, 0);
        }

        break;

    case P_TRX:
        get_ptt(r);
        break;

    default:
        if (func_of(p) != RIG_FUNC_NONE)
        {
            get_func(r, p, func_of(p));
        }

        break;
    }
}

static bool set_percent(struct radio *r, setting_t level, int64_t percent)
{
    value_t val;

    memset(&val, 0, sizeof(val));
    val.f = (float) percent / 100.0f;
    return set_level(r, level, val);
}

/* Sets the filter width, and finds out whether that was true.
 *
 * When an Icom-style radio refuses a width, Hamlib (4.7.2, icom_set_dsp_flt)
 * reports success, stops asking the radio for its width and answers with the
 * one that was refused. Only a new handle asks again, so the first change in
 * each mode is checked with one. */
static bool set_filter(struct radio *r, rmode_t mode, int width)
{
    struct pval before = rstate_get(&r->state, P_FILTER);
    struct pval after;
    int was = (int)(before.b - before.a);
    /* Hamlib's dummies live in the handle: a new one would be a new radio. */
    bool check = r->info.can_get[P_FILTER] && !(r->filter_works & mode)
                 && r->rig->caps->port_type != RIG_PORT_NONE;

    if ((r->filter_fixed & mode)
            || (check && (r->keyed || rstate_on(&r->state, P_TRX))))
    {
        return false;
    }

    if (!worked(r, rig_set_mode(r->rig, RIG_VFO_CURR, mode,
                                (pbwidth_t) width), "set_mode"))
    {
        return false;
    }

    if (!check)
    {
        return true;
    }

    if (!renew_handle(r))
    {
        return false;
    }

    get_mode(r);
    after = rstate_get(&r->state, P_FILTER);

    if (!before.known || !after.known || after.b - after.a != was)
    {
        r->filter_works |= mode;
        return true;
    }

    /* Not changed. A width close to the old one may have been rounded to it,
     * which says nothing. */
    if (abs(width - was) > 100 && abs(width - was) > was / 5)
    {
        log_msg(LOG_INFO, "%s: its filter width can't be set in this mode",
                r->info.name);
        r->filter_fixed |= mode;
    }

    return false;
}

static bool set_param(struct radio *r, enum param p, int64_t a, int64_t b)
{
    struct pval mode = rstate_get(&r->state, P_MODE);
    value_t val;
    int level;

    memset(&val, 0, sizeof(val));

    switch (p)
    {
    case P_FREQ:
        return worked(r, rig_set_freq(r->rig, RIG_VFO_CURR, (freq_t) a),
                      "set_freq");

    case P_FREQ_B:
        return worked(r, rig_set_freq(r->rig, other_vfo(r->vfo), (freq_t) a),
                      "set_freq");

    case P_MODE:
        return worked(r, rig_set_mode(r->rig, RIG_VFO_CURR, (rmode_t) a,
                                      RIG_PASSBAND_NOCHANGE), "set_mode");

    case P_FILTER:
        return mode.known && set_filter(r, (rmode_t) mode.a, (int)(b - a));

    case P_SPLIT:
        return worked(r, rig_set_split_vfo(r->rig, RIG_VFO_CURR,
                                           a ? RIG_SPLIT_ON : RIG_SPLIT_OFF,
                                           a ? other_vfo(r->vfo) : r->vfo),
                      "set_split");

    case P_RIT:
    case P_XIT:
        return set_offset(r, p, a);

    case P_RIT_ON:
    case P_XIT_ON:
        if (rit_by_offset(r, p))
        {
            bool rit = p == P_RIT_ON;

            return set_offset(r, rit ? P_RIT : P_XIT,
                              a ? (rit ? r->last_rit : r->last_xit) : 0);
        }

        return set_func(r, func_of(p), a != 0);

    case P_DRIVE:
        if (r->power_lent)
        {
            r->own_power = (float) a / 100.0f;
            rstate_set(&r->state, P_DRIVE, a, 0);
            return true;
        }

        return set_percent(r, RIG_LEVEL_RFPOWER, a);

    case P_AF:
        return set_percent(r, RIG_LEVEL_AF, a);

    case P_MON_LEVEL:
        return set_percent(r, RIG_LEVEL_MONITOR_GAIN, a);

    case P_AGC:
        if (!map_agc_to_hamlib((int) a, r->rig->caps->agc_levels,
                               r->rig->caps->agc_level_count, &level))
        {
            return false;
        }

        val.i = level;
        return set_level(r, RIG_LEVEL_AGC, val);

    case P_KEYSPD:
        val.i = (int) a;
        return set_level(r, RIG_LEVEL_KEYSPD, val);

    default:
        return func_of(p) != RIG_FUNC_NONE && set_func(r, func_of(p), a != 0);
    }
}

/* ---- transmitting ---- */

static void stop_cw(struct radio *r)
{
    if (r->rig->caps->stop_morse)
    {
        worked(r, rig_stop_morse(r->rig, RIG_VFO_CURR), "stop_morse");
    }

    r->cw_sending = false;
}

static int set_ptt(struct radio *r, ptt_t ptt)
{
    if (r->hooks.key)
    {
        bool ok = r->hooks.key(r->hooks.arg, ptt != RIG_PTT_OFF);

        /* Not twice for the same reason: the first try didn't do it. */
        if (ptt != RIG_PTT_OFF || (ok && !r->unkey_logged_at))
        {
            return ok ? RIG_OK : -RIG_ERJCTED;
        }
    }

    return rig_set_ptt(r->rig, RIG_VFO_CURR, ptt);
}

/* How long it took, and whether it had to wait for its turn: an answer the
 * radio owes to an earlier command can take seconds. */
static void log_unkeyed(struct radio *r, int64_t first_try, double on_air)
{
    int64_t asked;
    int64_t took;
    char waited[80] = "";

    pthread_mutex_lock(&r->lock);
    asked = r->unkey_asked_at;

    /* Asked again meanwhile: that one is still to come. */
    r->unkey_asked_at = r->want_unkey ? now_ms() : 0;
    pthread_mutex_unlock(&r->lock);
    took = asked ? now_ms() - asked : 0;

    if (asked && first_try - asked >= SLOW_UNKEY_MS)
    {
        snprintf(waited, sizeof(waited), ", %.1f s of it waiting for an earlier "
                 "command", (double)(first_try - asked) / 1000.0);
    }

    if (!asked)
    {
        log_msg(LOG_INFO, "%s: receiving again after %.1f s", r->info.name,
                on_air);
    }
    else if (on_air > 0.0)
    {
        log_msg(LOG_INFO, "%s: receiving again after %.1f s, confirmed %.2f s "
                "after the request%s", r->info.name, on_air,
                (double) took / 1000.0, waited);
    }
    else
    {
        log_msg(LOG_INFO, "%s: it was not transmitting, confirmed %.2f s after "
                "the request%s", r->info.name, (double) took / 1000.0, waited);
    }
}

/* One attempt to unkey. It counts only when the radio confirms it, or, if
 * the radio can't say, when it accepted the command. */
static bool try_unkey(struct radio *r)
{
    ptt_t ptt = RIG_PTT_OFF;
    int64_t first_try;

    if (!r->unkey_from)
    {
        r->unkey_from = now_ms();
    }

    if (r->cw_sending)
    {
        stop_cw(r);
    }

    if (!worked(r, set_ptt(r, RIG_PTT_OFF), "unkey"))
    {
        return false;
    }

    if (r->info.can_get[P_TRX])
    {
        bool answered = read_ptt(r, &ptt);

        /* For the other Kenwoods, "off" is news only after a while. */
        if (RIG_BACKEND_NUM(r->cfg.model) == RIG_KENWOOD
                && r->cfg.model != MODEL_SMARTSDR_CAT && !r->hooks.on_air
                && now_ms() - r->unkey_from < IF_CACHE_MS)
        {
            answered = false;
        }

        /* Reading it may just have turned out to be impossible. */
        if (r->info.can_get[P_TRX] && (!answered || ptt != RIG_PTT_OFF))
        {
            return false;
        }
    }

    if (connection_lost(r))
    {
        r->link_errors = LOST_AFTER;
        return false;
    }

    first_try = r->unkey_from;
    r->keyed = false;
    r->unkey_from = 0;
    rstate_set(&r->state, P_TRX, 0, 0);
    forget_tx_meters(r);
    tx_over(r);
    log_unkeyed(r, first_try, on_air_s(r));
    r->on_air_since = 0;
    return_power(r);
    return true;
}

static void do_unkey(struct radio *r)
{
    int64_t now = now_ms();
    unsigned client;

    pthread_mutex_lock(&r->lock);
    client = r->unkey_client;
    r->want_unkey = false;
    pthread_mutex_unlock(&r->lock);

    if (try_unkey(r))
    {
        r->unkey_logged_at = 0;
        post_done(r, REQ_UNKEY, P_TRX, client, true);
        return;
    }

    /* Many radios need a moment, so only a lasting delay is worth a line. */
    if (!r->unkey_logged_at)
    {
        r->unkey_logged_at = now - 5000 + UNKEY_PATIENCE_MS;
    }
    else if (now - r->unkey_logged_at > 5000)
    {
        log_msg(LOG_ERROR, "%s: the radio did not confirm the unkey; "
                "still trying", r->info.name);
        r->unkey_logged_at = now;
    }

    pthread_mutex_lock(&r->lock);
    r->want_unkey = true;
    pthread_mutex_unlock(&r->lock);
    r->unkey_retry_at = now_ms() + UNKEY_RETRY_MS;
}

static bool lend_power(struct radio *r, int64_t percent)
{
    value_t val;

    if (!get_level(r, P_DRIVE, RIG_LEVEL_RFPOWER, &val) || !isfinite(val.f))
    {
        return false;
    }

    /* Even if the next step fails: it may have arrived. */
    r->own_power = val.f;
    r->power_lent = true;
    return set_power(r, (float) percent / 100.0f);
}

static bool do_key(struct radio *r, const struct radio_req *req)
{
    /* Never on the air with a power nobody asked for. */
    if (!return_power(r) || (req->b >= 0 && !lend_power(r, req->b)))
    {
        return_power(r);
        return false;
    }

    if (req->a && r->hooks.prepare)
    {
        bool ok;

        r->prepared = true;
        ok = r->hooks.prepare(r->hooks.arg);

        /* That may have taken a while. */
        pthread_mutex_lock(&r->lock);
        ok = ok && !r->want_unkey && !r->stopping;
        pthread_mutex_unlock(&r->lock);

        if (!ok)
        {
            tx_over(r);
            return_power(r);
            return false;
        }
    }

    /* From here on tcid owes the radio an unkey, even if this fails: the
     * command may have arrived and only its answer been lost. */
    r->keyed = true;
    r->keyed_at = now_ms();
    r->on_air_since = r->keyed_at;
    r->keyed_seen = false;
    r->off_reads = 0;

    /* Some radios take the audio from their data input when told this way. For
     * all others Hamlib makes it a plain "on". */
    if (!worked(r, set_ptt(r, req->a ? RIG_PTT_ON_DATA : RIG_PTT_ON), "key"))
    {
        pthread_mutex_lock(&r->lock);
        ask_unkey(r, 0);
        pthread_mutex_unlock(&r->lock);
        return false;
    }

    rstate_set(&r->state, P_TRX, 1, 0);
    log_msg(LOG_INFO, "%s: transmitting", r->info.name);
    return true;
}

static bool send_cw(struct radio *r, const char *text)
{
    struct pval mode = rstate_get(&r->state, P_MODE);

    if (!mode.known || !map_mode_is_cw((rmode_t) mode.a))
    {
        return false;
    }

    if (!worked(r, rig_send_morse(r->rig, RIG_VFO_CURR, text), "send_morse"))
    {
        return false;
    }

    r->cw_sending = true;
    return true;
}

static void do_request(struct radio *r, const struct radio_req *req)
{
    bool ok = false;

    switch (req->kind)
    {
    case REQ_SET:
        ok = set_param(r, req->param, req->a, req->b);

        if (!r->open || connection_lost(r))
        {
            ok = false;
            break;
        }

        if (r->info.can_get[req->param] || rit_by_offset(r, req->param))
        {
            refresh(r, req->param);
        }
        else if (ok)
        {
            /* The radio can't be asked, so what it accepted is all we know. */
            rstate_set(&r->state, req->param, req->a, req->b);
        }

        break;

    case REQ_KEY:
        ok = do_key(r, req);
        break;

    case REQ_TUNE_POWER:
        ok = r->power_lent && r->keyed
             && set_power(r, (float) req->a / 100.0f);
        break;

    case REQ_CW_SEND:
        ok = send_cw(r, req->text);
        break;

    case REQ_CW_STOP:
        stop_cw(r);
        ok = true;
        break;

    case REQ_UNKEY:             /* never queued */
        return;
    }

    post_done(r, req->kind, req->param, req->client, ok);
}

/* ---- the link ---- */

RIG *radio_make_rig(const struct radio_config *cfg, char *err, size_t errlen)
{
    RIG *rig;
    char speed[16];
    int i;

    rig = rig_init((rig_model_t) cfg->model);

    if (!rig)
    {
        snprintf(err, errlen, "Hamlib has no radio model %d", cfg->model);
        return NULL;
    }

    snprintf(speed, sizeof(speed), "%d", cfg->speed);

    for (i = -4; i < cfg->n_conf; i++)
    {
        char name[128];
        const char *value;
        hamlib_token_t token;

        if (i == -4)
        {
            /* The SmartSDR CAT driver asks 13 times, 0.7 s apart, when a port
             * says no, and nothing else gets through, not even an unkey.
             * tcid asks again by itself. */
            snprintf(name, sizeof(name), "retry");
            value = cfg->model == MODEL_SMARTSDR_CAT ? "1" : "";
        }
        else if (i == -3)
        {
            /* tcid does its own polling. */
            snprintf(name, sizeof(name), "poll_interval");
            value = "0";
        }
        else if (i == -2)
        {
            snprintf(name, sizeof(name), "rig_pathname");
            value = cfg->device;
        }
        else if (i == -1)
        {
            snprintf(name, sizeof(name), "serial_speed");
            value = cfg->speed ? speed : "";
        }
        else
        {
            char *eq;

            snprintf(name, sizeof(name), "%s", cfg->conf[i]);
            eq = strchr(name, '=');
            *eq = '\0';         /* config.c checked it is there */
            value = eq + 1;
        }

        if (!value[0])
        {
            continue;
        }

        token = rig_token_lookup(rig, name);

        if (token == RIG_CONF_END
                || rig_set_conf(rig, token, value) != RIG_OK)
        {
            if (i <= -3)
            {
                continue;
            }

            snprintf(err, errlen, "model %d does not accept %s = %s",
                     cfg->model, name, value);
            rig_cleanup(rig);
            return NULL;
        }
    }

    return rig;
}

static bool make_rig(struct radio *r, char *err, size_t errlen)
{
    r->rig = radio_make_rig(&r->cfg, err, errlen);
    return r->rig != NULL;
}

static void lost(struct radio *r)
{
    log_msg(LOG_ERROR, "%s: no answer from the radio; will keep trying",
            r->info.name);
    rig_close(r->rig);
    rig_cleanup(r->rig);
    r->rig = NULL;
    r->open = false;
    r->link_errors = 0;
    r->reopen_ms = REOPEN_MIN_MS;
    r->reopen_at = now_ms() + r->reopen_ms;
    rstate_set(&r->state, P_TX_ENABLE, 0, 0);

    if (r->keyed)
    {
        /* It may still be on the air: unkey it before anything else. */
        pthread_mutex_lock(&r->lock);
        ask_unkey(r, r->unkey_client);
        pthread_mutex_unlock(&r->lock);
    }
}

/* Closes the radio and opens it again with nothing remembered. Not for use
 * while it is transmitting. */
static bool renew_handle(struct radio *r)
{
    char err[256];

    rig_close(r->rig);
    rig_cleanup(r->rig);
    r->rig = NULL;

    if (make_rig(r, err, sizeof(err)) && rig_open(r->rig) == RIG_OK)
    {
        rig_set_cache_timeout_ms(r->rig, HAMLIB_CACHE_ALL, 0);
        watch_connection(r);
        return true;
    }

    if (r->rig)
    {
        rig_cleanup(r->rig);
        r->rig = NULL;
    }

    log_msg(LOG_ERROR, "%s: lost while reopening it; will keep trying",
            r->info.name);
    r->open = false;
    r->link_errors = 0;
    r->reopen_ms = REOPEN_MIN_MS;
    r->reopen_at = now_ms();
    rstate_set(&r->state, P_TX_ENABLE, 0, 0);
    return false;
}

/* A SmartSDR CAT port can be set up for one slice. Asking the driver for the
 * other VFO then takes it a second and a half each time, and it calls that a
 * lost connection. */
static void look_for_vfo_b(struct radio *r)
{
    unsigned char answer[64] = "";
    unsigned char end = ';';

    if (r->cfg.model != MODEL_SMARTSDR_CAT
            || rig_send_raw(r->rig, (const unsigned char *) "FB;", 3, answer,
                            sizeof(answer) - 1, &end) < 0
            || answer[0] != '?')
    {
        return;
    }

    log_msg(LOG_INFO, "%s: this CAT port has no VFO B", r->info.name);
    only_vfo_a(r);
    pthread_mutex_lock(&r->lock);
    r->shared_info = r->info;
    pthread_mutex_unlock(&r->lock);
}

static void try_open(struct radio *r)
{
    struct radio_event found = { EV_INFO, REQ_SET, P_FREQ, 0, true };
    char err[256];
    int rc = -RIG_EINTERNAL;

    if (!r->rig && !make_rig(r, err, sizeof(err)))
    {
        log_msg(LOG_ERROR, "%s", err);
    }
    else
    {
        rc = rig_open(r->rig);
    }

    if (rc != RIG_OK)
    {
        if (r->reopen_ms <= REOPEN_MIN_MS)
        {
            log_msg(LOG_ERROR, "%s: can't open %s: %.80s", r->info.name,
                    r->cfg.device[0] ? r->cfg.device : "the radio",
                    reason(rc));
        }

        if (r->rig)
        {
            rig_cleanup(r->rig);
            r->rig = NULL;
        }

        r->reopen_ms = r->reopen_ms * 2 > REOPEN_MAX_MS ? REOPEN_MAX_MS
                       : r->reopen_ms * 2;
        r->reopen_at = now_ms() + r->reopen_ms;
        return;
    }

    /* Every poll must ask the radio, not Hamlib's memory of it. */
    rig_set_cache_timeout_ms(r->rig, HAMLIB_CACHE_ALL, 0);
    watch_connection(r);
    r->open = true;
    r->reopen_ms = REOPEN_MIN_MS;
    r->link_errors = 0;
    r->vfo = RIG_VFO_A;
    r->step = 0;
    r->slow = S_FIRST_SLOW;
    r->first_pass = true;
    r->ptt_answered = false;
    memset(r->answered, 0, sizeof(r->answered));
    memset(r->refused, 0, sizeof(r->refused));
    r->filter_works = r->filter_fixed = 0;
    r->cycle_at = now_ms();
    read_info(r);
    look_for_vfo_b(r);
    post(r, &found);
    get_vfo(r);
    rstate_set(&r->state, P_TX_ENABLE, r->info.can_tx, 0);
    log_msg(LOG_INFO, "%s: connected", r->info.name);
}

/* ---- the thread ---- */

/* While transmitting in split some radios answer with the transmit VFO, which
 * would look as if the receiver had moved. */
static bool vfo_is_reliable(struct radio *r)
{
    return !rstate_on(&r->state, P_TRX) || !rstate_on(&r->state, P_SPLIT);
}

static void slow_step(struct radio *r, int s)
{
    static const enum param params[S_COUNT] =
    {
        [S_FREQ_B] = P_FREQ_B, [S_RIT] = P_RIT,
        [S_XIT] = P_XIT, [S_LOCK] = P_LOCK, [S_DRIVE] = P_DRIVE,
        [S_AGC] = P_AGC, [S_NB] = P_NB, [S_NR] = P_NR, [S_ANF] = P_ANF,
        [S_APF] = P_APF, [S_NF] = P_NF, [S_SQL] = P_SQL, [S_AF] = P_AF,
        [S_MUTE] = P_MUTE, [S_MON] = P_MON, [S_MON_LEVEL] = P_MON_LEVEL,
        [S_KEYSPD] = P_KEYSPD, [S_RIT_ON] = P_RIT_ON, [S_XIT_ON] = P_XIT_ON,
    };

    if ((s == S_VFO || s == S_FREQ_B) && !vfo_is_reliable(r))
    {
        return;
    }

    if (s == S_VFO)
    {
        get_vfo(r);
    }
    else
    {
        refresh(r, params[s]);
    }
}

static bool slow_step_useful(const struct radio *r, int s)
{
    switch (s)
    {
    case S_VFO:
        return r->info.channels == 2;

    case S_FREQ_B:
        return r->info.can_get[P_FREQ_B];

    case S_RIT:
        return r->info.can_get[P_RIT];

    case S_XIT:
        return r->info.can_get[P_XIT];

    case S_LOCK:
        return r->info.can_get[P_LOCK];

    case S_DRIVE:
        return r->info.can_get[P_DRIVE];

    case S_AGC:
        return r->info.can_get[P_AGC];

    case S_NB:
        return r->info.can_get[P_NB];

    case S_NR:
        return r->info.can_get[P_NR];

    case S_ANF:
        return r->info.can_get[P_ANF];

    case S_APF:
        return r->info.can_get[P_APF];

    case S_NF:
        return r->info.can_get[P_NF];

    case S_SQL:
        return r->info.can_get[P_SQL];

    case S_AF:
        return r->info.can_get[P_AF];

    case S_MUTE:
        return r->info.can_get[P_MUTE];

    case S_MON:
        return r->info.can_get[P_MON];

    case S_MON_LEVEL:
        return r->info.can_get[P_MON_LEVEL];

    case S_KEYSPD:
        return r->info.can_get[P_KEYSPD];

    case S_RIT_ON:
        return r->info.can_get[P_RIT_ON];

    case S_XIT_ON:
        return r->info.can_get[P_XIT_ON];

    default:
        return false;
    }
}

static void poll_dial(struct radio *r)
{
    struct pval before = rstate_get(&r->state, P_FREQ);

    if (!vfo_is_reliable(r))
    {
        return;
    }

    get_freq(r, P_FREQ);

    if (before.known && rstate_get(&r->state, P_FREQ).a != before.a)
    {
        r->dial_until = now_ms() + DIAL_MS;
    }
}

static void poll_step(struct radio *r)
{
    bool all_done = false;
    int tries;

    /* It must not take a turn without asking anything. */
    if (r->step == S_SPLIT && !r->info.can_get[P_SPLIT])
    {
        r->step++;
    }

    /* Every other question while the dial moves, so that the display follows
     * it on a slow link too. */
    if (now_ms() < r->dial_until)
    {
        r->dial_turn = !r->dial_turn;

        if (r->dial_turn)
        {
            poll_dial(r);
            r->reqs_since_poll = 0;
            return;
        }
    }

    switch (r->step)
    {
    case S_PTT:
        get_ptt(r);
        break;

    case S_FREQ:
        if (now_ms() >= r->dial_until)
        {
            poll_dial(r);
        }

        break;

    case S_MODE:
        if (vfo_is_reliable(r))
        {
            get_mode(r);
        }

        break;

    case S_SPLIT:
        refresh(r, P_SPLIT);
        break;

    case S_METERS:
        get_meters(r);
        break;

    default:
        for (tries = S_FIRST_SLOW; tries < S_COUNT; tries++)
        {
            int s = r->slow;

            if (++r->slow == S_COUNT)
            {
                r->slow = S_FIRST_SLOW;
                all_done = true;
            }

            if (slow_step_useful(r, s))
            {
                slow_step(r, s);
                break;
            }
        }

        break;
    }

    r->reqs_since_poll = 0;

    if (r->first_pass && r->step >= S_FIRST_SLOW)
    {
        r->first_pass = !all_done;
        return;
    }

    if (++r->step >= S_FIRST_SLOW + SLOW_PER_CYCLE)
    {
        int64_t now = now_ms();

        r->step = 0;
        r->cycle_at += now < r->dial_until ? 0 : r->cfg.poll_ms;

        if (r->cycle_at < now)
        {
            r->cycle_at = now;
        }
    }
}

static void wait_until(struct radio *r, int64_t when)
{
    int64_t ms = when - now_ms();
    struct timespec ts;

    if (ms <= 0)
    {
        return;
    }

    /* Not the wall clock: setting that back must not delay an unkey. */
#ifdef __APPLE__
    ts.tv_sec = (time_t)(ms / 1000);
    ts.tv_nsec = (long)(ms % 1000) * 1000000;
    pthread_cond_timedwait_relative_np(&r->wake, &r->lock, &ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += (time_t)(ms / 1000);
    ts.tv_nsec += (long)(ms % 1000) * 1000000;

    if (ts.tv_nsec >= 1000000000)
    {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000;
    }

    pthread_cond_timedwait(&r->wake, &r->lock, &ts);
#endif
}

static void *radio_thread(void *arg)
{
    struct radio *r = arg;
    struct radio_req req;

    pthread_mutex_lock(&r->lock);

    while (!r->stopping)
    {
        int64_t now = now_ms();

        if (r->open && connection_lost(r))
        {
            r->link_errors = LOST_AFTER;
        }

        if (r->open && r->link_errors >= LOST_AFTER)
        {
            pthread_mutex_unlock(&r->lock);
            lost(r);
            pthread_mutex_lock(&r->lock);
        }
        else if (!r->open)
        {
            if (now >= r->reopen_at)
            {
                pthread_mutex_unlock(&r->lock);
                try_open(r);
                pthread_mutex_lock(&r->lock);
            }
            else if (r->q_len > 0)
            {
                /* Settings asked for now shouldn't arrive minutes later. */
                req = r->queue[0];
                drop_request(r, 0);
                pthread_mutex_unlock(&r->lock);
                post_done(r, req.kind, req.param, req.client, false);
                pthread_mutex_lock(&r->lock);
            }
            else
            {
                wait_until(r, r->reopen_at);
            }
        }
        else if (r->want_unkey)
        {
            /* Nothing else is sent until the radio is off the air. */
            if (now >= r->unkey_retry_at)
            {
                pthread_mutex_unlock(&r->lock);
                do_unkey(r);
                pthread_mutex_lock(&r->lock);
            }
            else
            {
                wait_until(r, r->unkey_retry_at);
            }
        }
        else if (r->q_len > 0 && (r->reqs_since_poll < REQS_PER_POLL
                                  || now < r->cycle_at))
        {
            req = r->queue[0];
            drop_request(r, 0);
            r->reqs_since_poll++;
            pthread_mutex_unlock(&r->lock);
            do_request(r, &req);
            pthread_mutex_lock(&r->lock);
        }
        else if (r->step > 0 || now >= r->cycle_at)
        {
            pthread_mutex_unlock(&r->lock);

            /* The operator ended a tune carrier at the radio, or the last try
             * failed. */
            if (r->step == 0 && r->power_lent && !r->keyed)
            {
                return_power(r);
            }

            poll_step(r);
            pthread_mutex_lock(&r->lock);
        }
        else
        {
            wait_until(r, r->cycle_at);
        }
    }

    pthread_mutex_unlock(&r->lock);

    if (r->open)
    {
        int64_t give_up = now_ms() + STOP_UNKEY_MS;

        while ((r->keyed || r->cw_sending) && now_ms() < give_up)
        {
            if (try_unkey(r))
            {
                break;
            }

            hl_usleep(UNKEY_RETRY_MS * 1000);
        }

        rig_close(r->rig);
    }

    if (r->power_lent)
    {
        log_msg(LOG_ERROR, "%s: stopped without putting the power back to "
                "%.0f%%", r->info.name, r->own_power * 100.0);
    }

    if (r->keyed)
    {
        log_msg(LOG_ERROR, "%s: STOPPED WITHOUT A CONFIRMED UNKEY. "
                "Check that the radio is not transmitting.", r->info.name);
    }

    return NULL;
}

struct radio *radio_create(const struct radio_config *cfg,
                           void (*notify)(void *), void *arg,
                           char *err, size_t errlen)
{
    struct radio *r = calloc(1, sizeof(*r));
#ifndef __APPLE__
    pthread_condattr_t attr;
#endif

    if (!r)
    {
        snprintf(err, errlen, "out of memory");
        return NULL;
    }

    r->cfg = *cfg;
    r->notify = notify;
    r->notify_arg = arg;
    r->vfo = RIG_VFO_A;
    r->slow = S_FIRST_SLOW;
    r->reopen_ms = REOPEN_MIN_MS;
    pthread_mutex_init(&r->lock, NULL);
#ifdef __APPLE__
    pthread_cond_init(&r->wake, NULL);
#else
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&r->wake, &attr);
    pthread_condattr_destroy(&attr);
#endif
    rstate_init(&r->state);

    if (!make_rig(r, err, errlen))
    {
        radio_destroy(r);
        return NULL;
    }

    read_info(r);
    rstate_set(&r->state, P_TX_ENABLE, 0, 0);
    return r;
}

void radio_set_hooks(struct radio *r, const struct radio_hooks *hooks)
{
    r->hooks = *hooks;
}

bool radio_start(struct radio *r)
{
    r->started = pthread_create(&r->thread, NULL, radio_thread, r) == 0;
    return r->started;
}

void radio_destroy(struct radio *r)
{
    if (!r)
    {
        return;
    }

    if (r->started)
    {
        pthread_mutex_lock(&r->lock);
        r->stopping = true;
        pthread_cond_signal(&r->wake);
        pthread_mutex_unlock(&r->lock);
        pthread_join(r->thread, NULL);
    }

    if (r->rig)
    {
        rig_cleanup(r->rig);
    }

    rstate_destroy(&r->state);
    pthread_cond_destroy(&r->wake);
    pthread_mutex_destroy(&r->lock);
    free(r);
}

void radio_get_info(struct radio *r, struct radio_info *info)
{
    pthread_mutex_lock(&r->lock);
    *info = r->shared_info;
    pthread_mutex_unlock(&r->lock);
}

struct rstate *radio_state(struct radio *r)
{
    return &r->state;
}
