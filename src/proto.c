/*
 * proto.c - the TCI server's behavior: what each command does and who is told
 *
 * Section numbers refer to the TCI Protocol 2.1 specification.
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "proto.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "cw.h"
#include "map.h"
#include "tci.h"
#include "util.h"

#define HOLD_MS          200    /* 4.7, note 6 */
#define HOLD_CW_MS       500
#define OPERATOR_MS      1000
#define SENSOR_MS        200
#define DEFAULT_WPM      20
#define TUNE_PERCENT     10     /* until a client sets it, as in AetherSDR */
#define NO_MIC_DBM       "-100.0"

#define ON_OFF(x)        ((x) ? "true" : "false")

/* Settings that are only on or off, one per receiver. A radio without one
 * answers "false": that is its real state. */
static const struct
{
    const char *name;
    enum param param;           /* P_COUNT: no Hamlib radio has it */
} switches[] =
{
    { "rit_enable",    P_RIT_ON },
    { "xit_enable",    P_XIT_ON },
    { "split_enable",  P_SPLIT },
    { "lock",          P_LOCK },
    { "sql_enable",    P_SQL },
    { "rx_nb_enable",  P_NB },
    { "rx_nr_enable",  P_NR },
    { "rx_anf_enable", P_ANF },
    { "rx_apf_enable", P_APF },
    { "rx_nf_enable",  P_NF },
    { "rx_mute",       P_MUTE },
    { "rx_bin_enable", P_COUNT },
    { "rx_anc_enable", P_COUNT },
    { "rx_dse_enable", P_COUNT },
};

#define N_SWITCHES (sizeof(switches) / sizeof(switches[0]))

struct text
{
    char buf[PROTO_TEXT_MAX];
    size_t len;
};

static void add(struct text *t, const char *fmt, ...)
#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
;

static void add(struct text *t, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(t->buf + t->len, sizeof(t->buf) - t->len, fmt, ap);
    va_end(ap);

    if (n > 0 && (size_t) n < sizeof(t->buf) - t->len)
    {
        t->len += (size_t) n;
    }
    else
    {
        t->buf[t->len] = '\0';  /* never half a command */
    }
}

static void text_init(struct text *t)
{
    t->buf[0] = '\0';
    t->len = 0;
}

static struct proto_client *find_client(struct proto *p, unsigned id)
{
    int i;

    for (i = 0; id && i < MAX_CLIENTS; i++)
    {
        if (p->client[i].id == id)
        {
            return &p->client[i];
        }
    }

    return NULL;
}

static void send_to(struct proto *p, unsigned client, const struct text *t)
{
    if (t->len && find_client(p, client))
    {
        p->send(p->send_arg, client, t->buf);
    }
}

static void send_all(struct proto *p, const struct text *t)
{
    int i;

    for (i = 0; t->len && i < MAX_CLIENTS; i++)
    {
        if (p->client[i].id)
        {
            p->send(p->send_arg, p->client[i].id, t->buf);
        }
    }
}

/* ---- describing the state ---- */

static void add_switch(struct text *t, int r, enum param param, bool on)
{
    size_t i;

    for (i = 0; i < N_SWITCHES; i++)
    {
        if (switches[i].param == param)
        {
            add(t, "%s:%d,%s;", switches[i].name, r, ON_OFF(on));
        }
    }
}

/* What is known about one parameter, as TCI says it. Nothing if it isn't
 * known. Settings TCI has only once are taken from the first receiver. */
static void add_param(struct proto *p, struct text *t, int r, enum param param)
{
    struct pval v = rstate_get(p->radio[r].state, param);
    char mode[32];
    int channel;

    if (!v.known)
    {
        return;
    }

    switch (param)
    {
    case P_FREQ:
        add(t, "vfo:%d,0,%lld;dds:%d,%lld;", r, (long long) v.a, r,
            (long long) v.a);
        break;

    case P_FREQ_B:
        add(t, "vfo:%d,1,%lld;", r, (long long) v.a);
        break;

    case P_MODE:
        map_mode_name((rmode_t) v.a, mode, sizeof(mode));

        if (mode[0])
        {
            add(t, "modulation:%d,%s;", r, mode);
        }

        break;

    case P_FILTER:
        add(t, "rx_filter_band:%d,%lld,%lld;", r, (long long) v.a,
            (long long) v.b);
        break;

    case P_RIT:
        add(t, "rit_offset:%d,%lld;", r, (long long) v.a);
        break;

    case P_XIT:
        add(t, "xit_offset:%d,%lld;", r, (long long) v.a);
        break;

    case P_DRIVE:
        add(t, "drive:%d,%lld;", r, (long long) v.a);
        break;

    case P_AGC:
        add(t, "agc_mode:%d,%s;", r, map_agc_name((int) v.a));
        break;

    case P_AF:
        add(t, "rx_volume:%d,0,%d;", r, map_db_from_percent((int) v.a));

        if (r == 0)
        {
            add(t, "volume:%d;", map_db_from_percent((int) v.a));
        }

        break;

    case P_MUTE:
        add_switch(t, r, param, v.a != 0);

        if (r == 0)
        {
            add(t, "mute:%s;", ON_OFF(v.a));
        }

        break;

    case P_MON:
        if (r == 0)
        {
            add(t, "mon_enable:%s;", ON_OFF(v.a));
        }

        break;

    case P_MON_LEVEL:
        if (r == 0)
        {
            add(t, "mon_volume:%d;", map_db_from_percent((int) v.a));
        }

        break;

    case P_KEYSPD:
        if (r == 0)
        {
            add(t, "cw_macros_speed:%lld;cw_keyer_speed:%lld;",
                (long long) v.a, (long long) v.a);
        }

        break;

    case P_LOCK:
        add_switch(t, r, param, v.a != 0);

        /* The lock of a radio holds the dial, whichever VFO is on it. */
        for (channel = 0; channel < p->radio[r].info->channels; channel++)
        {
            add(t, "vfo_lock:%d,%d,%s;", r, channel, ON_OFF(v.a));
        }

        break;

    case P_TRX:
        add(t, "trx:%d,%s;", r, ON_OFF(v.a));
        break;

    case P_TX_ENABLE:
        add(t, "tx_enable:%d,%s;", r, ON_OFF(v.a));
        break;

    default:
        add_switch(t, r, param, v.a != 0);
        break;
    }
}

static bool tuning(const struct proto *p, int r)
{
    /* Until the radio has confirmed the unkey, it is still on the air. */
    return p->tx.kind == TX_TUNE && p->tx.radio == r
           && (p->tx.phase == TX_ON
               || (p->tx.phase == TX_UNKEYING && p->tune_told[r]));
}

static bool can_tune(const struct proto *p, int r)
{
    return p->radio[r].info->can_tx && p->radio[r].sound_ready;
}

/* The power a tune carrier goes out at, in percent. Until a client sets it, it
 * is low, and never above the radio's own. -1 = not known, or it can't be
 * changed: such a radio tunes with what is set on it. */
static int tune_power(const struct proto *p, int r)
{
    struct pval drive = rstate_get(p->radio[r].state, P_DRIVE);

    if (!can_tune(p, r) || !p->radio[r].info->can_tune_power)
    {
        return -1;
    }

    if (p->tune_drive[r] >= 0)
    {
        return p->tune_drive[r];
    }

    /* A new drive doesn't change the carrier that is on the air. */
    if (p->tx.phase != TX_FREE && p->tx.kind == TX_TUNE && p->tx.radio == r
            && p->tune_drive_told[r] >= 0)
    {
        return p->tune_drive_told[r];
    }

    if (!drive.known)
    {
        return -1;
    }

    return drive.a < TUNE_PERCENT ? (int) drive.a : TUNE_PERCENT;
}

static void add_tune_drive(struct proto *p, struct text *t, int r)
{
    int percent = tune_power(p, r);

    if (percent >= 0)
    {
        add(t, "tune_drive:%d,%d;", r, percent);
    }
}

static void add_audio(struct proto *p, struct text *t, unsigned client,
                      const char *name)
{
    struct audio_client *c = p->audio ? audio_find(p->audio, client) : NULL;

    if (!c)
    {
        return;
    }

    if (!name || strcmp(name, "audio_samplerate") == 0)
    {
        add(t, "audio_samplerate:%d;", c->rate);
    }

    if (!name || strcmp(name, "audio_stream_sample_type") == 0)
    {
        add(t, "audio_stream_sample_type:%s;", sample_format_name(c->format));
    }

    if (!name || strcmp(name, "audio_stream_channels") == 0)
    {
        add(t, "audio_stream_channels:%d;", c->channels);
    }

    if (!name || strcmp(name, "audio_stream_samples") == 0)
    {
        add(t, "audio_stream_samples:%d;", audio_samples(c));
    }

    if (!name || strcmp(name, "tx_stream_audio_buffering") == 0)
    {
        add(t, "tx_stream_audio_buffering:%d;", c->buffer_ms);
    }
}

static void add_trx(struct proto *p, struct text *t, int r)
{
    add(t, "trx:%d,%s;", r, ON_OFF(rstate_on(p->radio[r].state, P_TRX)));
}

/* The transmit frequency of the first receiver's radio, or of the one that is
 * transmitting. 0 if not known. */
static int64_t tx_frequency(struct proto *p)
{
    int r = p->tx.phase != TX_FREE && p->tx.radio >= 0 ? p->tx.radio : 0;
    struct rstate *s = p->radio[r].state;
    struct pval hz = rstate_get(s, rstate_on(s, P_SPLIT) ? P_FREQ_B : P_FREQ);
    struct pval xit = rstate_get(s, P_XIT);

    if (!hz.known)
    {
        return 0;
    }

    return hz.a + (rstate_on(s, P_XIT_ON) && xit.known ? xit.a : 0);
}

static void reply(struct proto *p, unsigned client, int r, enum param param)
{
    struct text t;

    text_init(&t);
    add_param(p, &t, r, param);
    send_to(p, client, &t);
}

/* The initialization commands (4.1), without READY. */
static void describe(struct proto *p, struct text *t)
{
    const struct radio_info *first = p->radio[0].info;
    int64_t low = first->min_hz;
    int64_t high = first->max_hz;
    rmode_t modes = 0;
    bool can_tx = false;
    int channels = 1;
    char list[512];
    int r;

    /* One description covers every receiver, so it is the widest. */
    for (r = 0; r < p->n_radios; r++)
    {
        const struct radio_info *info = p->radio[r].info;

        low = info->min_hz < low ? info->min_hz : low;
        high = info->max_hz > high ? info->max_hz : high;
        channels = info->channels > channels ? info->channels : channels;
        modes |= info->modes;
        can_tx |= info->can_tx;
    }

    map_mode_list(modes, list, sizeof(list));

    text_init(t);
    add(t, "vfo_limits:%lld,%lld;", (long long) low, (long long) high);
    add(t, "if_limits:0,0;");
    add(t, "trx_count:%d;", p->n_radios);
    add(t, "channels_count:%d;", channels);
    add(t, "device:%s;", p->n_radios == 1 ? first->name : "tcid");
    add(t, "receive_only:%s;", ON_OFF(!can_tx));
    add(t, "modulations_list:%s;", list);
    /* The name AetherSDR and other clients look for to use the current
     * command formats. */
    add(t, "protocol:ExpertSDR3,2.1;");
    snprintf(p->described, sizeof(p->described), "%s", t->buf);
}

static void send_greeting(struct proto *p, unsigned client)
{
    struct text t;
    int r;
    int i;

    describe(p, &t);
    send_to(p, client, &t);

    /* A setting left out here is one this radio doesn't have, or that hasn't
     * been read yet. */
    for (r = 0; r < p->n_radios; r++)
    {
        text_init(&t);
        add(&t, "rx_enable:%d,true;", r);

        for (i = 0; i < P_COUNT; i++)
        {
            if (!(P_BIT(i) & P_METERS) && i != P_TRX)
            {
                add_param(p, &t, r, (enum param) i);
            }
        }

        add_trx(p, &t, r);
        add(&t, "tune:%d,%s;", r, ON_OFF(tuning(p, r)));
        add_tune_drive(p, &t, r);
        send_to(p, client, &t);
    }

    text_init(&t);
    add_audio(p, &t, client, NULL);

    if (tx_frequency(p))
    {
        add(&t, "tx_frequency:%lld;", (long long) tx_frequency(p));
    }

    add(&t, "start;ready;");
    send_to(p, client, &t);
}

/* ---- changing things ---- */

static bool submit(struct proto *p, int r, const struct radio_req *req)
{
    return p->radio[r].submit(p->radio[r].ctx, req);
}

static bool request(struct proto *p, int r, enum req_kind kind, unsigned client)
{
    struct radio_req req;

    memset(&req, 0, sizeof(req));
    req.kind = kind;
    req.param = P_TRX;
    req.client = client;
    return submit(p, r, &req);
}

static bool on_air(struct proto *p)
{
    int r;

    for (r = 0; r < p->n_radios; r++)
    {
        if (rstate_on(p->radio[r].state, P_TRX))
        {
            return true;
        }
    }

    return false;
}

/* False if someone else is transmitting, or the radio is too busy. */
static bool key(struct proto *p, int r, unsigned client, enum tx_kind kind,
                enum tx_source source)
{
    bool already = p->tx.phase == TX_KEYING || p->tx.phase == TX_ON;
    struct radio_req req;

    if (!txlock_key(&p->tx, client, r, kind, on_air(p)) || already)
    {
        return false;
    }

    p->source = source;
    p->tune_since = 0;
    memset(&req, 0, sizeof(req));
    req.kind = REQ_KEY;
    req.param = P_TRX;
    req.client = client;
    req.a = source != TXS_RADIO;
    req.b = -1;

    if (kind == TX_TUNE && p->radio[r].info->can_tune_power)
    {
        int percent = tune_power(p, r);

        req.b = percent >= 0 ? percent : TUNE_PERCENT;
    }

    if (!submit(p, r, &req))
    {
        txlock_keyed(&p->tx, r, false);
        return false;
    }

    return true;
}

/* A parameter someone else is changing can't be taken over until they have
 * left it alone for a moment (4.7, note 6). */
static bool take_hold(struct proto *p, int r, enum param param,
                      unsigned client, int64_t now)
{
    struct proto_hold *h = &p->hold[r][param];

    if (now < h->until && h->client != client)
    {
        return false;
    }

    h->client = client;
    h->until = now + (param == P_KEYSPD ? HOLD_CW_MS : HOLD_MS);
    p->client_at[r] = now;
    return true;
}

static void set(struct proto *p, unsigned client, int r, enum param param,
                int64_t a, int64_t b, int64_t now)
{
    struct radio_req req;

    memset(&req, 0, sizeof(req));
    req.kind = REQ_SET;
    req.param = param;
    req.a = a;
    req.b = b;
    req.client = client;

    if (!p->radio[r].info->can_set[param]
            || !take_hold(p, r, param, client, now) || !submit(p, r, &req))
    {
        reply(p, client, r, param);
    }
}

/* A setting TCI has only once goes to every receiver. */
static void set_everywhere(struct proto *p, unsigned client, enum param param,
                           int64_t a, int64_t now)
{
    int r;

    for (r = 0; r < p->n_radios; r++)
    {
        set(p, client, r, param, a, 0, now);
    }
}

static void unkey(struct proto *p, int r, unsigned client)
{
    txlock_unkey(&p->tx, r);
    request(p, r, REQ_UNKEY, client);
}

/* In a voice mode, whatever is behind a DAX device transmits its microphone. */
static bool mode_fits(const struct proto *p, int r)
{
    struct pval mode = rstate_get(p->radio[r].state, P_MODE);

    return !p->radio[r].data_only
           || (mode.known && map_mode_is_data((rmode_t) mode.a));
}

static bool sound_ready(const struct proto *p, int r)
{
    const struct proto_radio *radio = &p->radio[r];

    if (!mode_fits(p, r))
    {
        log_msg(LOG_INFO, "not in a data mode: the microphone could be on the "
                "air instead of the program's audio (see tx_modes)");
        return false;
    }

    return radio->sound_ready && radio->sound_ready(radio->sound);
}

/* A steady carrier: a tone from tcid, in any mode that passes it. */
static void cmd_tune(struct proto *p, unsigned client, int r,
                     const struct tci_cmd *cmd)
{
    struct pval mode = rstate_get(p->radio[r].state, P_MODE);
    struct text t;

    if (cmd->argc >= 2)
    {
        if (!tci_arg_bool(cmd, 1))
        {
            /* Not a transmission of another kind: that isn't tuning. */
            if (p->tx.phase != TX_FREE && p->tx.kind == TX_TUNE
                    && p->tx.radio == r)
            {
                unkey(p, r, client);
                return;
            }
        }
        else if (can_tune(p, r) && sound_ready(p, r)
                 && rstate_on(p->radio[r].state, P_TX_ENABLE)
                 && !(mode.known && map_mode_is_cw((rmode_t) mode.a))
                 && key(p, r, client, TX_TUNE, TXS_TONE))
        {
            return;
        }
    }

    text_init(&t);
    add(&t, "tune:%d,%s;", r, ON_OFF(tuning(p, r)));
    send_to(p, client, &t);
}

static void cmd_tune_drive(struct proto *p, unsigned client, int r,
                           const struct tci_cmd *cmd)
{
    struct text t;
    int64_t percent;

    text_init(&t);

    if (tci_arg_int(cmd, 1, &percent) && percent >= 0 && percent <= 100
            && can_tune(p, r) && p->radio[r].info->can_tune_power)
    {
        struct radio_req req;

        p->tune_drive[r] = p->tune_drive_told[r] = (int) percent;
        add_tune_drive(p, &t, r);
        send_all(p, &t);

        if (tuning(p, r))
        {
            memset(&req, 0, sizeof(req));
            req.kind = REQ_TUNE_POWER;
            req.param = P_DRIVE;
            req.a = percent;
            req.client = client;
            submit(p, r, &req);
        }

        return;
    }

    add_tune_drive(p, &t, r);
    send_to(p, client, &t);
}

static void cmd_trx(struct proto *p, unsigned client, int r,
                    const struct tci_cmd *cmd)
{
    const struct radio_info *info = p->radio[r].info;
    struct text t;

    if (cmd->argc >= 2 && info->can_tx)
    {
        /* Anything that isn't "true" unkeys, so that a garbled command
         * can't leave the radio on the air. */
        if (!tci_arg_bool(cmd, 1))
        {
            unkey(p, r, client);
            return;
        }

        /* A client that names its own audio as the source needs a sound
         * device to send it to. Keying without one would put the microphone
         * on the air. */
        bool tci = cmd->argc >= 3 && strcasecmp(cmd->argv[2], "tci") == 0;

        if (rstate_on(p->radio[r].state, P_TX_ENABLE)
                && (!tci || sound_ready(p, r))
                && key(p, r, client, TX_PTT, tci ? TXS_CLIENT : TXS_RADIO))
        {
            return;             /* the answer comes from the radio */
        }

        log_msg(LOG_INFO, "client %u asks to start transmitting: not possible "
                "now, or already on", client);
    }

    text_init(&t);
    add_trx(p, &t, r);
    send_to(p, client, &t);
}

static void cw_send(struct proto *p, unsigned client, int r, const char *text,
                    bool replace, int64_t now)
{
    struct rstate *s = p->radio[r].state;
    struct pval mode = rstate_get(s, P_MODE);
    struct pval wpm = rstate_get(s, P_KEYSPD);
    bool busy = p->tx.phase != TX_FREE && p->tx.kind == TX_CW;
    struct radio_req req;

    if (!text[0] || !p->radio[r].info->can_cw_text
            || !rstate_on(s, P_TX_ENABLE)
            || !mode.known || !map_mode_is_cw((rmode_t) mode.a)
            || !txlock_key(&p->tx, client, r, TX_CW, on_air(p)))
    {
        return;
    }

    if (replace && busy)
    {
        request(p, r, REQ_CW_STOP, client);
        p->cw_until = now;
    }

    memset(&req, 0, sizeof(req));
    req.kind = REQ_CW_SEND;
    req.client = client;
    snprintf(req.text, sizeof(req.text), "%s", text);

    if (!submit(p, r, &req))
    {
        if (!busy)
        {
            txlock_keyed(&p->tx, r, false);
        }

        return;
    }

    p->cw_until = (busy && p->cw_until > now ? p->cw_until : now)
                  + cw_duration_ms(req.text,
                                   wpm.known ? (int) wpm.a : DEFAULT_WPM);
    p->cw_empty_sent = false;
}

static void cw_stop(struct proto *p, unsigned client)
{
    int r;

    for (r = 0; r < p->n_radios; r++)
    {
        if (p->radio[r].info->can_cw_text)
        {
            if (p->tx.kind == TX_CW)
            {
                txlock_unkey(&p->tx, r);
            }

            request(p, r, REQ_CW_STOP, client);
        }
    }
}

/* ---- commands ---- */

/* How this client wants its audio. It hears what it got. */
static void cmd_audio(struct proto *p, unsigned client,
                      const struct tci_cmd *cmd)
{
    struct audio_client *c = p->audio ? audio_find(p->audio, client) : NULL;
    const char *name = cmd->name;
    struct text t;
    int64_t n;

    if (!c)
    {
        return;
    }

    if (strcmp(name, "audio_stream_sample_type") == 0)
    {
        if (cmd->argc >= 1)
        {
            audio_set_format(c, cmd->argv[0]);
        }
    }
    else if (tci_arg_int(cmd, 0, &n))
    {
        if (strcmp(name, "audio_samplerate") == 0)
        {
            audio_set_rate(c, n);
        }
        else if (strcmp(name, "audio_stream_channels") == 0)
        {
            audio_set_channels(c, n);
        }
        else if (strcmp(name, "audio_stream_samples") == 0)
        {
            audio_set_samples(c, n);
        }
        else if (strcmp(name, "tx_stream_audio_buffering") == 0)
        {
            audio_set_buffering(c, n);
        }
    }

    text_init(&t);
    add_audio(p, &t, client, name);
    send_to(p, client, &t);
}

/* Commands without a receiver number. True if `cmd` was one. */
static bool global_command(struct proto *p, unsigned client,
                           const struct tci_cmd *cmd, int64_t now)
{
    static const char *const no_reply[] =
    {
        /* Nothing in a Hamlib radio answers to these. */
        "cw_terminal", "keyer", "spot", "spot_delete", "spot_clear",
        "set_in_focus", "hw_sensors_enable", "cw_macros_delay",
        "iq_samplerate", "iq_start", "iq_stop", "line_out_start",
        "line_out_stop",
        "line_out_recorder_start", "line_out_recorder_save",
        "line_out_recorder_break",
    };
    struct proto_client *c = find_client(p, client);
    const char *name = cmd->name;
    struct text t;
    int64_t n = 0;
    bool number = tci_arg_int(cmd, 0, &n);
    size_t i;

    text_init(&t);

    if (strcmp(name, "start") == 0 || strcmp(name, "stop") == 0)
    {
        /* tcid never turns a radio on or off, so it is always started. */
        add(&t, "start;");
        send_to(p, client, &t);
    }
    else if (strcmp(name, "volume") == 0 || strcmp(name, "mon_volume") == 0)
    {
        enum param param = name[0] == 'v' ? P_AF : P_MON_LEVEL;

        if (number && n >= -60 && n <= 0)
        {
            set_everywhere(p, client, param, map_percent_from_db((double) n),
                           now);
        }
        else
        {
            reply(p, client, 0, param);
        }
    }
    else if (strcmp(name, "mute") == 0 || strcmp(name, "mon_enable") == 0)
    {
        enum param param = name[1] == 'u' ? P_MUTE : P_MON;
        const struct radio_info *info = p->radio[0].info;

        if (!info->can_get[param] && !info->can_set[param])
        {
            add(&t, "%s:false;", name);
            send_to(p, client, &t);
        }
        else if (cmd->argc >= 1)
        {
            set_everywhere(p, client, param, tci_arg_bool(cmd, 0), now);
        }
        else
        {
            reply(p, client, 0, param);
        }
    }
    else if (strcmp(name, "cw_macros_speed") == 0
             || strcmp(name, "cw_keyer_speed") == 0)
    {
        if (number && n >= 1 && n <= 60)
        {
            set_everywhere(p, client, P_KEYSPD, n, now);
        }
        else
        {
            reply(p, client, 0, P_KEYSPD);
        }
    }
    else if (strcmp(name, "cw_macros_speed_up") == 0
             || strcmp(name, "cw_macros_speed_down") == 0)
    {
        struct pval wpm = rstate_get(p->radio[0].state, P_KEYSPD);

        if (number && n > 0 && n <= 60 && wpm.known)
        {
            n = name[16] == 'u' ? wpm.a + n : wpm.a - n;
            set_everywhere(p, client, P_KEYSPD, n < 1 ? 1 : n > 60 ? 60 : n,
                           now);
        }
    }
    else if (strcmp(name, "cw_macros_stop") == 0)
    {
        cw_stop(p, client);
    }
    else if (strcmp(name, "digl_offset") == 0
             || strcmp(name, "digu_offset") == 0)
    {
        add(&t, "%s:0;", name);
        send_to(p, client, &t);
    }
    else if (strcmp(name, "rx_sensors_enable") == 0
             || strcmp(name, "tx_sensors_enable") == 0)
    {
        bool on = tci_arg_bool(cmd, 0);
        int64_t ms = SENSOR_MS;

        if (tci_arg_int(cmd, 1, &ms))
        {
            ms = ms < 30 ? 30 : ms > 1000 ? 1000 : ms;
        }

        if (name[0] == 'r')
        {
            c->rx_sensors = on;
            c->rx_interval = (int) ms;
            c->rx_due = now;
            memset(c->rx_sent, 0, sizeof(c->rx_sent));
        }
        else
        {
            c->tx_sensors = on;
            c->tx_interval = (int) ms;
            c->tx_due = now;
        }
    }
    else if (strcmp(name, "audio_samplerate") == 0
             || strncmp(name, "audio_stream_", 13) == 0
             || strcmp(name, "tx_stream_audio_buffering") == 0)
    {
        cmd_audio(p, client, cmd);
    }
    else
    {
        for (i = 0; i < sizeof(no_reply) / sizeof(no_reply[0]); i++)
        {
            if (strcmp(name, no_reply[i]) == 0)
            {
                return true;
            }
        }

        return false;
    }

    return true;
}

static void cmd_vfo(struct proto *p, unsigned client, int r,
                    const struct tci_cmd *cmd, int64_t now)
{
    const struct radio_info *info = p->radio[r].info;
    int64_t channel;
    int64_t hz;
    enum param param;

    if (!tci_arg_int(cmd, 1, &channel) || channel < 0
            || channel >= info->channels)
    {
        return;
    }

    param = channel ? P_FREQ_B : P_FREQ;

    if (tci_arg_int(cmd, 2, &hz) && hz >= info->min_hz && hz <= info->max_hz)
    {
        set(p, client, r, param, hz, 0, now);
    }
    else
    {
        reply(p, client, r, param);
    }
}

/* Commands whose first argument is a receiver. */
static void receiver_command(struct proto *p, unsigned client,
                             const struct tci_cmd *cmd, int64_t now)
{
    const struct radio_info *info;
    const char *name = cmd->name;
    char cw[CW_TEXT_MAX];
    struct text t;
    int64_t r64;
    int64_t a;
    int64_t b;
    int agc;
    size_t i;
    int r;

    /* Without a valid receiver a command is ignored (4.7, note 5). */
    if (!tci_arg_int(cmd, 0, &r64) || r64 < 0 || r64 >= p->n_radios)
    {
        return;
    }

    r = (int) r64;
    info = p->radio[r].info;
    text_init(&t);

    for (i = 0; i < N_SWITCHES; i++)
    {
        enum param param = switches[i].param;

        if (strcmp(name, switches[i].name) != 0)
        {
            continue;
        }

        /* Not known and never will be, unless a client tries to set it. */
        if (param == P_COUNT || (!info->can_get[param]
                                 && (!info->can_set[param] || cmd->argc < 2)
                                 && !rstate_get(p->radio[r].state,
                                                param).known))
        {
            add(&t, "%s:%d,false;", name, r);
            send_to(p, client, &t);
        }
        else if (cmd->argc >= 2)
        {
            set(p, client, r, param, tci_arg_bool(cmd, 1), 0, now);
        }
        else
        {
            reply(p, client, r, param);
        }

        return;
    }

    if (strcmp(name, "trx") == 0)
    {
        cmd_trx(p, client, r, cmd);
    }
    else if (strcmp(name, "vfo") == 0)
    {
        cmd_vfo(p, client, r, cmd, now);
    }
    else if (strcmp(name, "dds") == 0)
    {
        if (tci_arg_int(cmd, 1, &a) && a >= info->min_hz && a <= info->max_hz)
        {
            set(p, client, r, P_FREQ, a, 0, now);
        }
        else
        {
            reply(p, client, r, P_FREQ);
        }
    }
    else if (strcmp(name, "if") == 0)
    {
        /* The dial is the center of the receiver, so there is no offset. */
        if (tci_arg_int(cmd, 1, &a) && a >= 0 && a < info->channels)
        {
            add(&t, "if:%d,%d,0;", r, (int) a);
            send_to(p, client, &t);
        }
    }
    else if (strcmp(name, "modulation") == 0)
    {
        rmode_t mode = cmd->argc >= 2 ? map_mode_find(cmd->argv[1],
                       info->modes) : RIG_MODE_NONE;

        if (mode != RIG_MODE_NONE)
        {
            set(p, client, r, P_MODE, (int64_t) mode, 0, now);
        }
        else
        {
            reply(p, client, r, P_MODE);
        }
    }
    else if (strcmp(name, "rx_filter_band") == 0)
    {
        if (tci_arg_int(cmd, 1, &a) && tci_arg_int(cmd, 2, &b) && a < b
                && b - a <= 1000000)
        {
            set(p, client, r, P_FILTER, a, b, now);
        }
        else
        {
            reply(p, client, r, P_FILTER);
        }
    }
    else if (strcmp(name, "rit_offset") == 0
             || strcmp(name, "xit_offset") == 0)
    {
        enum param param = name[0] == 'r' ? P_RIT : P_XIT;

        if (tci_arg_int(cmd, 1, &a) && a >= -100000 && a <= 100000)
        {
            set(p, client, r, param, a, 0, now);
        }
        else
        {
            reply(p, client, r, param);
        }
    }
    else if (strcmp(name, "drive") == 0)
    {
        if (tci_arg_int(cmd, 1, &a) && a >= 0 && a <= 100)
        {
            set(p, client, r, P_DRIVE, a, 0, now);
        }
        else
        {
            reply(p, client, r, P_DRIVE);
        }
    }
    else if (strcmp(name, "agc_mode") == 0)
    {
        if (cmd->argc < 2)
        {
            reply(p, client, r, P_AGC);
        }
        else if (map_agc_find(cmd->argv[1], &agc))
        {
            set(p, client, r, P_AGC, agc, 0, now);
        }
    }
    else if (strcmp(name, "rx_volume") == 0)
    {
        if (!tci_arg_int(cmd, 1, &a) || a != 0)
        {
            return;
        }

        if (tci_arg_int(cmd, 2, &b) && b >= -60 && b <= 0)
        {
            set(p, client, r, P_AF, map_percent_from_db((double) b), 0, now);
        }
        else
        {
            reply(p, client, r, P_AF);
        }
    }
    else if (strcmp(name, "tx_enable") == 0)
    {
        reply(p, client, r, P_TX_ENABLE);
    }
    else if (strcmp(name, "rx_enable") == 0)
    {
        add(&t, "rx_enable:%d,true;", r);
        send_to(p, client, &t);
    }
    else if (strcmp(name, "rx_channel_enable") == 0)
    {
        /* Channel B is where a split transmits; it isn't a second receiver. */
        if (tci_arg_int(cmd, 1, &a) && a >= 0 && a < info->channels)
        {
            add(&t, "rx_channel_enable:%d,%d,%s;", r, (int) a, ON_OFF(a == 0));
            send_to(p, client, &t);
        }
    }
    else if (strcmp(name, "tune") == 0)
    {
        cmd_tune(p, client, r, cmd);
    }
    else if (strcmp(name, "tune_drive") == 0)
    {
        cmd_tune_drive(p, client, r, cmd);
    }
    else if (strcmp(name, "audio_start") == 0
             || strcmp(name, "audio_stop") == 0)
    {
        struct audio_client *c = p->audio ? audio_find(p->audio, client)
                                 : NULL;

        if (c)
        {
            audio_rx_enable(c, r, strcmp(name, "audio_start") == 0);

            /* Not in the specification, but AetherSDR's server says it back
             * too, and WSJT-X gives up without it. */
            add(&t, "%s:%d;", name, r);
            send_to(p, client, &t);
        }
    }
    else if (strcmp(name, "cw_macros") == 0)
    {
        if (cmd->argc >= 2)
        {
            cw_macro_text(cw, sizeof(cw), cmd->argv[1]);
            cw_send(p, client, r, cw, false, now);
        }
    }
    else if (strcmp(name, "cw_msg") == 0)
    {
        /* The one-argument form corrects a callsign not sent yet. The text is
         * in the radio's keyer by then, so it is too late. */
        cw_msg_text(cw, sizeof(cw), cmd);
        cw_send(p, client, r, cw, true, now);
    }

    /* Everything else is ignored without a reply (4.7, note 5). */
}

/* ---- the interface ---- */

void proto_init(struct proto *p,
                void (*send)(void *arg, unsigned client, const char *text),
                void *send_arg)
{
    memset(p, 0, sizeof(*p));
    p->send = send;
    p->send_arg = send_arg;
    p->cw_empty_sent = true;
    txlock_init(&p->tx);
    memset(p->tune_drive, -1, sizeof(p->tune_drive));
    memset(p->tune_drive_told, -1, sizeof(p->tune_drive_told));
    p->tune_limit_ms = 30000;
}

void proto_add_radio(struct proto *p, const struct proto_radio *radio)
{
    if (p->n_radios < MAX_RADIOS)
    {
        p->radio[p->n_radios++] = *radio;
    }
}

bool proto_connect(struct proto *p, unsigned client, int64_t now)
{
    int i;

    (void) now;

    for (i = 0; i < MAX_CLIENTS; i++)
    {
        if (!p->client[i].id)
        {
            memset(&p->client[i], 0, sizeof(p->client[i]));
            p->client[i].id = client;

            if (p->audio)
            {
                audio_connect(p->audio, client);
            }

            send_greeting(p, client);
            return true;
        }
    }

    return false;
}

void proto_disconnect(struct proto *p, unsigned client)
{
    struct proto_client *c = find_client(p, client);

    if (!c)
    {
        return;
    }

    c->id = 0;

    if (p->audio)
    {
        audio_disconnect(p->audio, client);
    }

    if (txlock_owner(&p->tx) == client && p->tx.phase != TX_UNKEYING)
    {
        log_msg(LOG_INFO, "client %u left while transmitting: unkeying",
                client);
        unkey(p, p->tx.radio, 0);
    }
}

void proto_text(struct proto *p, unsigned client, const char *text, int64_t now)
{
    struct tci_cmd cmd;
    enum tci_parse result;

    while (find_client(p, client)
            && (result = tci_next(&text, &cmd)) != TCI_END)
    {
        if (result == TCI_OK && !global_command(p, client, &cmd, now))
        {
            receiver_command(p, client, &cmd, now);
        }
    }
}

void proto_event(struct proto *p, int r, const struct radio_event *ev,
                 int64_t now)
{
    struct rstate *s = p->radio[r].state;
    struct text t;

    text_init(&t);

    if (ev->kind == EV_RADIO_OFF)
    {
        txlock_radio_off(&p->tx, r);
        return;
    }

    if (ev->kind == EV_INFO)
    {
        char before[sizeof(p->described)];

        /* Clients that came before the radio did were told what the driver
         * knew then. */
        snprintf(before, sizeof(before), "%s", p->described);
        describe(p, &t);

        if (strcmp(before, p->described) != 0)
        {
            send_all(p, &t);
        }

        return;
    }

    switch (ev->req)
    {
    case REQ_SET:
        if (ev->client)
        {
            p->client_at[r] = now;
        }

        /* A change goes to everyone on the next tick, this client included.
         * Without one the client still needs to hear the real value. */
        if (!ev->ok && !rstate_get(s, ev->param).known)
        {
            /* A switch the radio wouldn't turn on is off. */
            add_switch(&t, r, ev->param, false);
            send_to(p, ev->client, &t);
        }
        else if (!rstate_is_dirty(s, ev->param))
        {
            reply(p, ev->client, r, ev->param);
        }

        break;

    case REQ_KEY:
        if (!ev->ok && p->tx.phase == TX_KEYING && p->tx.kind == TX_TUNE)
        {
            add(&t, "tune:%d,false;", r);
        }

        txlock_keyed(&p->tx, r, ev->ok);

        if (!rstate_is_dirty(s, P_TRX))
        {
            add_trx(p, &t, r);
        }

        send_to(p, ev->client, &t);

        break;

    case REQ_UNKEY:
        if (p->tx.kind == TX_CW && p->tx.radio == r)
        {
            p->cw_until = now;
        }

        txlock_unkeyed(&p->tx, r);

        if (!rstate_is_dirty(s, P_TRX))
        {
            add_trx(p, &t, r);
            send_to(p, ev->client, &t);
        }

        break;

    case REQ_TUNE_POWER:
        break;

    case REQ_CW_SEND:
        txlock_keyed(&p->tx, r, ev->ok);

        if (!ev->ok)
        {
            p->cw_until = now;
        }

        break;

    case REQ_CW_STOP:
        if (p->tx.kind == TX_CW && p->tx.phase == TX_UNKEYING)
        {
            txlock_unkeyed(&p->tx, r);
            p->cw_until = now;
        }

        break;
    }
}

static void tick_cw(struct proto *p, int64_t now)
{
    struct text t;
    int r = p->tx.radio;

    if (p->cw_empty_sent || now < p->cw_until)
    {
        return;
    }

    text_init(&t);
    add(&t, "cw_macros_empty:%d;", r < 0 ? 0 : r);
    send_all(p, &t);
    p->cw_empty_sent = true;
}

static void tick_sensors(struct proto *p, struct proto_client *c, int64_t now)
{
    struct text t;
    int r;

    text_init(&t);

    if (c->rx_sensors && now >= c->rx_due)
    {
        c->rx_due = now + c->rx_interval;

        for (r = 0; r < p->n_radios; r++)
        {
            struct pval v = rstate_get(p->radio[r].state, P_SMETER);
            struct pval *sent = &c->rx_sent[r];

            if (v.known && (!sent->known || sent->a != v.a)
                    && !rstate_on(p->radio[r].state, P_TRX))
            {
                *sent = v;
                add(&t, "rx_sensors:%d,%d.0;rx_channel_sensors:%d,0,%d.0;", r,
                    (int) v.a, r, (int) v.a);
            }
        }
    }

    if (c->tx_sensors && now >= c->tx_due)
    {
        c->tx_due = now + c->tx_interval;

        for (r = 0; r < p->n_radios; r++)
        {
            struct rstate *s = p->radio[r].state;
            struct pval w = rstate_get(s, P_TX_POWER);
            struct pval swr = rstate_get(s, P_SWR);

            /* The spec wants all five values. Hamlib has no microphone level,
             * and one power reading serves as both average and peak. An SWR
             * of 0.0, which can't occur, means not known. */
            if (rstate_on(s, P_TRX) && (w.known || swr.known))
            {
                double watts = w.known ? (double) w.a / 10.0 : 0.0;

                add(&t, "tx_sensors:%d,%s,%.1f,%.1f,%.1f;", r, NO_MIC_DBM,
                    watts, watts, swr.known ? (double) swr.a / 100.0 : 0.0);
            }
        }
    }

    send_to(p, c->id, &t);
}

/* For a client that has hung, or forgotten: the carrier needs nothing from it
 * and would stay on. */
static void tick_tune_limit(struct proto *p, int64_t now)
{
    if (p->tx.kind != TX_TUNE
            || (p->tx.phase != TX_KEYING && p->tx.phase != TX_ON))
    {
        return;
    }

    if (!p->tune_since)
    {
        p->tune_since = now;
    }
    else if (now - p->tune_since >= p->tune_limit_ms)
    {
        log_msg(LOG_INFO, "tuning for %d s, the longest allowed (tune_limit): "
                "unkeying", p->tune_limit_ms / 1000);
        unkey(p, p->tx.radio, 0);
    }
}

void proto_tick(struct proto *p, int64_t now)
{
    int64_t hz;
    struct text t;
    int r;
    int i;

    /* Not one sample of silence more than needed if the sound device is
     * pulled out. */
    if ((p->tx.phase == TX_KEYING || p->tx.phase == TX_ON)
            && p->tx.kind != TX_CW && p->source != TXS_RADIO
            && !sound_ready(p, p->tx.radio))
    {
        log_msg(LOG_ERROR, "the program's audio can't go out any more: "
                "unkeying");
        unkey(p, p->tx.radio, 0);
    }

    tick_tune_limit(p, now);

    for (r = 0; r < p->n_radios; r++)
    {
        int percent = tune_power(p, r);
        uint32_t dirty = rstate_take_dirty(p->radio[r].state)
                         & ~(uint32_t) P_METERS;
        /* A client's change can move other settings with it, as a mode does
         * the filter. That isn't the operator. */
        bool operator_did = !p->client_at[r]
                            || now - p->client_at[r] > OPERATOR_MS;

        text_init(&t);

        for (i = 0; i < P_COUNT; i++)
        {
            struct proto_hold *h = &p->hold[r][i];

            if (!(dirty & P_BIT(i)))
            {
                continue;
            }

            add_param(p, &t, r, (enum param) i);

            /* The operator is turning this one, and comes first (3.5). */
            if (operator_did && (p->seen[r] & P_BIT(i)))
            {
                h->client = 0;
                h->until = now + HOLD_MS;
            }
        }

        p->seen[r] |= dirty;

        if (percent >= 0 && percent != p->tune_drive_told[r])
        {
            p->tune_drive_told[r] = percent;
            add_tune_drive(p, &t, r);
        }

        if (tuning(p, r) != p->tune_told[r])
        {
            p->tune_told[r] = tuning(p, r);
            add(&t, "tune:%d,%s;", r, ON_OFF(p->tune_told[r]));
        }

        send_all(p, &t);
    }

    hz = tx_frequency(p);

    if (hz && hz != p->tx_freq)
    {
        p->tx_freq = hz;
        text_init(&t);
        add(&t, "tx_frequency:%lld;", (long long) hz);
        send_all(p, &t);
    }

    tick_cw(p, now);

    /* The radio's keyer is done and the radio is back in receive. */
    if (p->tx.kind == TX_CW && p->tx.phase == TX_ON && now >= p->cw_until
            && !rstate_on(p->radio[p->tx.radio].state, P_TRX))
    {
        txlock_init(&p->tx);
    }

    for (i = 0; i < MAX_CLIENTS; i++)
    {
        if (p->client[i].id)
        {
            tick_sensors(p, &p->client[i], now);
        }
    }
}

enum tx_source proto_tx_source(const struct proto *p, unsigned *client,
                               int *radio)
{
    *client = p->tx.client;
    *radio = p->tx.radio;
    return p->tx.phase == TX_ON && p->tx.kind != TX_CW ? p->source : TXS_RADIO;
}

bool proto_busy(const struct proto *p, int radio)
{
    return (p->tx.phase != TX_FREE && p->tx.radio == radio)
           || rstate_on(p->radio[radio].state, P_TRX);
}

unsigned proto_tx_client(const struct proto *p)
{
    return txlock_owner(&p->tx);
}
