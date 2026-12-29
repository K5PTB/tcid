/*
 * server.c - the WebSocket side of tcid
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "server.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <libwebsockets.h>

#include "audio.h"
#include "flex.h"
#include "proto.h"
#include "radio.h"
#include "sound.h"
#include "util.h"

#define TICK_MS        30       /* 4.7, note 7 */
#define FRAME_MAX      4096
#define IN_MAX         65536
#define OUT_MAX        (1024 * 1024)
#define AUDIO_OUT_MAX  (256 * 1024)     /* a second and more of the largest */
#define IDLE_PING_MS   20000
#define IDLE_DROP_MS   60000
#define TX_PING_MS     1000

struct packet
{
    struct packet *next;
    size_t len;
    unsigned char data[];       /* LWS_PRE bytes, then the frame */
};

struct session
{
    struct lws *wsi;
    unsigned id;                /* 0 until the greeting has been sent */
    char peer[64];
    char *in;
    size_t in_len;
    char *out;
    size_t out_len;
    size_t out_size;
    struct packet *audio;       /* the oldest first */
    size_t audio_len;
    bool audio_dropped;
    int64_t heard_at;
    int64_t pinged_at;
    bool want_ping;
    bool closing;
};

struct server
{
    const struct config *cfg;
    struct lws_context *context;
    struct proto proto;
    struct audio audio;
    struct sound *sound[MAX_RADIOS];
    struct flex *flex[MAX_RADIOS];
    struct pipe *pipe[MAX_RADIOS];      /* of one of these, or NULL */
    struct radio *radio[MAX_RADIOS];
    struct radio_info info[MAX_RADIOS];
    struct session *session[MAX_CLIENTS];
    unsigned next_id;
    lws_sorted_usec_list_t timer;
    int64_t link_timeout_ms;
};

static struct server srv;
static volatile sig_atomic_t stop_requested;

static struct session *by_id(unsigned id)
{
    int i;

    for (i = 0; i < MAX_CLIENTS; i++)
    {
        if (srv.session[i] && srv.session[i]->id == id)
        {
            return srv.session[i];
        }
    }

    return NULL;
}

/* Takes effect when the library next offers to write. */
static void close_session(struct session *s, const char *why)
{
    if (!s->closing)
    {
        log_msg(LOG_INFO, "client %u (%s): %s", s->id, s->peer, why);
        s->closing = true;
        lws_set_timeout(s->wsi, PENDING_TIMEOUT_CLOSE_SEND, LWS_TO_KILL_ASYNC);
    }
}

static void send_text(void *arg, unsigned client, const char *text)
{
    struct session *s = by_id(client);
    size_t len = strlen(text);

    (void) arg;

    if (!s || s->closing)
    {
        return;
    }

    if (s->out_len + len > OUT_MAX)
    {
        close_session(s, "not reading what it is sent; closed");
        return;
    }

    if (s->out_len + len > s->out_size)
    {
        size_t size = (s->out_len + len) * 2;
        char *out = realloc(s->out, size);

        if (!out)
        {
            close_session(s, "out of memory; closed");
            return;
        }

        s->out = out;
        s->out_size = size;
    }

    memcpy(s->out + s->out_len, text, len);
    s->out_len += len;
    log_msg(LOG_DEBUG, "client %u < %s", client, text);
    lws_callback_on_writable(s->wsi);
}

static void drop_audio(struct session *s)
{
    while (s->audio)
    {
        struct packet *p = s->audio;

        s->audio = p->next;
        free(p);
    }

    s->audio_len = 0;
}

static void send_audio(void *arg, unsigned client, const unsigned char *frame,
                       size_t len)
{
    struct session *s = by_id(client);
    struct stream_header h;
    struct packet **end;
    struct packet *p;

    (void) arg;

    if (!s || s->closing || !stream_get_header(frame, len, &h))
    {
        return;
    }

    if (h.type == STREAM_TX_CHRONO && h.count == 0)
    {
        drop_audio(s);          /* received before: it would only delay this */
    }

    /* A slow link loses audio rather than its place in time. */
    if (s->audio_len + len > AUDIO_OUT_MAX)
    {
        if (!s->audio_dropped)
        {
            log_msg(LOG_INFO, "client %u: too slow for its audio; some is left "
                    "out", client);
        }

        s->audio_dropped = true;
        return;
    }

    p = malloc(sizeof(*p) + LWS_PRE + len);

    if (!p)
    {
        return;
    }

    p->next = NULL;
    p->len = len;
    memcpy(p->data + LWS_PRE, frame, len);

    for (end = &s->audio; *end; end = &(*end)->next)
    {
    }

    *end = p;
    s->audio_len += len;
    lws_callback_on_writable(s->wsi);
}

/* Brings the audio in line with who is transmitting. After anything that can
 * change that, so that an unkey silences the audio at once. */
static void follow(void)
{
    enum tx_source source;
    unsigned client;
    int radio;
    int r;

    if (!srv.proto.audio)
    {
        return;
    }

    for (r = 0; r < srv.proto.n_radios; r++)
    {
        bool busy = proto_busy(&srv.proto, r);

        audio_pause(&srv.audio, r, busy);

        if (srv.pipe[r])
        {
            pipe_listen(srv.pipe[r], !busy && audio_wanted(&srv.audio, r));
        }
    }

    source = proto_tx_source(&srv.proto, &client, &radio);
    audio_transmit(&srv.audio, source, client, radio);
}

/* The client is gone, whether or not its socket is. */
static void leave(struct session *s)
{
    if (s->id)
    {
        proto_disconnect(&srv.proto, s->id);
        follow();
    }
}

static void radio_events(void)
{
    struct radio_event ev;
    int64_t now = now_ms();
    int r;

    for (r = 0; r < srv.proto.n_radios; r++)
    {
        while (radio_next_event(srv.radio[r], &ev))
        {
            if (ev.kind == EV_INFO)
            {
                radio_get_info(srv.radio[r], &srv.info[r]);
            }

            proto_event(&srv.proto, r, &ev, now);
        }
    }

    follow();
}

static void check_links(int64_t now)
{
    unsigned tx = proto_tx_client(&srv.proto);
    int i;

    for (i = 0; i < MAX_CLIENTS; i++)
    {
        struct session *s = srv.session[i];
        bool sending;

        if (!s || s->closing)
        {
            continue;
        }

        sending = tx && s->id == tx;

        /* A lost network doesn't look like a disconnect. While a client has
         * the radio on the air, its silence must end the transmission. */
        if (now - s->heard_at > (sending ? srv.link_timeout_ms : IDLE_DROP_MS))
        {
            leave(s);
            close_session(s, "stopped answering; closed");
        }
        else if (now - s->heard_at >= (sending ? TX_PING_MS : IDLE_PING_MS)
                 && now - s->pinged_at >= (sending ? TX_PING_MS
                                           : IDLE_PING_MS))
        {
            s->pinged_at = now;
            s->want_ping = true;
            lws_callback_on_writable(s->wsi);
        }
    }
}

static void tick(lws_sorted_usec_list_t *timer)
{
    int64_t now = now_ms();

    radio_events();
    proto_tick(&srv.proto, now);
    follow();
    check_links(now);
    lws_sul_schedule(srv.context, 0, timer, tick, TICK_MS * LWS_US_PER_MS);
}

/* Called on the threads of the radios and the sound devices. */
static void on_news(void *arg)
{
    (void) arg;

    if (srv.context)
    {
        lws_cancel_service(srv.context);
    }
}

static bool page_allowed(struct lws *wsi)
{
    char origin[256] = "";
    char host[256] = "";

    if (lws_hdr_total_length(wsi, WSI_TOKEN_ORIGIN) > 0
            && lws_hdr_copy(wsi, origin, sizeof(origin),
                            WSI_TOKEN_ORIGIN) < 0)
    {
        return false;           /* too long to check */
    }

    if (lws_hdr_copy(wsi, host, sizeof(host), WSI_TOKEN_HOST) < 0)
    {
        host[0] = '\0';
    }

    if (origin_allowed(origin, host, srv.cfg->allow_origin))
    {
        return true;
    }

    log_msg(LOG_INFO, "refused a web page from %s (see allow_origin)", origin);
    return false;
}

static int on_connect(struct lws *wsi, struct session *s)
{
    int i;

    memset(s, 0, sizeof(*s));
    s->wsi = wsi;
    s->heard_at = s->pinged_at = now_ms();
    lws_get_peer_simple(wsi, s->peer, sizeof(s->peer));

    for (i = 0; i < MAX_CLIENTS; i++)
    {
        if (!srv.session[i])
        {
            break;
        }
    }

    if (i == MAX_CLIENTS)
    {
        log_msg(LOG_ERROR, "%s refused: %d clients already", s->peer,
                MAX_CLIENTS);
        return -1;
    }

    srv.session[i] = s;
    s->id = ++srv.next_id;
    log_msg(LOG_INFO, "client %u connected from %s", s->id, s->peer);
    return proto_connect(&srv.proto, s->id, now_ms()) ? 0 : -1;
}

static void on_close(struct session *s)
{
    int i;

    for (i = 0; i < MAX_CLIENTS; i++)
    {
        if (srv.session[i] == s)
        {
            log_msg(LOG_INFO, "client %u disconnected", s->id);
            leave(s);
            srv.session[i] = NULL;
        }
    }

    free(s->in);
    free(s->out);
    drop_audio(s);
    s->in = s->out = NULL;
}

static int on_receive(struct lws *wsi, struct session *s, const char *data,
                      size_t len)
{
    char *in;

    s->heard_at = now_ms();

    if (s->closing)
    {
        return 0;
    }

    if (s->in_len + len > IN_MAX)
    {
        log_msg(LOG_INFO, "client %u: message too long; closed", s->id);
        return -1;
    }

    in = realloc(s->in, s->in_len + len + 1);

    if (!in)
    {
        return -1;
    }

    s->in = in;
    memcpy(in + s->in_len, data, len);
    s->in_len += len;
    in[s->in_len] = '\0';

    if (lws_is_final_fragment(wsi) && !lws_remaining_packet_payload(wsi))
    {
        if (lws_frame_is_binary(wsi))
        {
            audio_binary(&srv.audio, s->id, (unsigned char *) in, s->in_len);
        }
        else
        {
            log_msg(LOG_DEBUG, "client %u > %s", s->id, in);
            proto_text(&srv.proto, s->id, in, now_ms());
            follow();
        }

        s->in_len = 0;
    }

    return 0;
}

static int on_writable(struct lws *wsi, struct session *s)
{
    unsigned char frame[LWS_PRE + FRAME_MAX];
    size_t len = s->out_len;

    if (s->closing)
    {
        return -1;
    }

    if (s->want_ping)
    {
        s->want_ping = false;

        /* Not empty: the library doesn't report the answer to an empty
         * ping. */
        memcpy(frame + LWS_PRE, "tcid", 4);

        if (lws_write(wsi, frame + LWS_PRE, 4, LWS_WRITE_PING) < 0)
        {
            return -1;
        }
    }
    else if (len)
    {
        if (len > FRAME_MAX)
        {
            /* Whole commands only. None is longer than a frame. */
            for (len = FRAME_MAX; len > 1 && s->out[len - 1] != ';'; len--)
            {
            }
        }

        memcpy(frame + LWS_PRE, s->out, len);

        if (lws_write(wsi, frame + LWS_PRE, len, LWS_WRITE_TEXT) < (int) len)
        {
            return -1;
        }

        s->out_len -= len;
        memmove(s->out, s->out + len, s->out_len);
    }

    else if (s->audio)
    {
        struct packet *p = s->audio;
        int sent = lws_write(wsi, p->data + LWS_PRE, p->len, LWS_WRITE_BINARY);

        s->audio = p->next;
        s->audio_len -= p->len;
        s->audio_dropped = s->audio_dropped && s->audio;

        if (sent < (int) p->len)
        {
            free(p);
            return -1;
        }

        free(p);
    }

    if (s->out_len || s->want_ping || s->audio)
    {
        lws_callback_on_writable(wsi);
    }

    return 0;
}

static int callback(struct lws *wsi, enum lws_callback_reasons reason,
                    void *user, void *in, size_t len)
{
    struct session *s = user;

    switch (reason)
    {
    case LWS_CALLBACK_FILTER_PROTOCOL_CONNECTION:
        return page_allowed(wsi) ? 0 : -1;

    case LWS_CALLBACK_ESTABLISHED:
        return on_connect(wsi, s);

    case LWS_CALLBACK_CLOSED:
        on_close(s);
        return 0;

    case LWS_CALLBACK_RECEIVE:
        return on_receive(wsi, s, in, len);

    case LWS_CALLBACK_RECEIVE_PONG:
        s->heard_at = now_ms();
        return 0;

    case LWS_CALLBACK_SERVER_WRITEABLE:
        return on_writable(wsi, s);

    case LWS_CALLBACK_EVENT_WAIT_CANCELLED:
        radio_events();
        audio_pump(&srv.audio);
        return 0;

    default:
        return lws_callback_http_dummy(wsi, reason, user, in, len);
    }
}

static const struct lws_protocols protocols[] =
{
    { "tci", callback, sizeof(struct session), FRAME_MAX, 0, NULL, 0 },
    LWS_PROTOCOL_LIST_TERM
};

static void library_log(int level, const char *line)
{
    int len = (int) strcspn(line, "\n");

    log_msg(level == LLL_ERR ? LOG_ERROR : LOG_DEBUG, "network: %.*s", len,
            line);
}

static bool submit(void *ctx, const struct radio_req *req)
{
    return radio_submit(ctx, req);
}

static bool sound_ready(void *sound)
{
    return sound_can_send(sound);
}

static bool flex_ready(void *flex)
{
    return flex_can_send(flex);
}

static bool is_radio(const char *name)
{
    return strcasecmp(name, SOUND_RADIO) == 0;
}

/* A FlexRadio's second connection. It is of use without audio too. */
static bool open_flex(int i, struct proto_radio *pr, int slice)
{
    const struct radio_config *cfg = &srv.cfg->radio[i];
    bool out = is_radio(cfg->audio_out);
    struct radio_hooks hooks = { 0 };

    srv.flex[i] = flex_create(cfg->device, slice, is_radio(cfg->audio_in), out,
                              on_news, NULL);

    if (!srv.flex[i])
    {
        log_msg(LOG_ERROR, "can't start the connection for the radio's audio");
        return false;
    }

    hooks.arg = srv.flex[i];
    hooks.on_air = flex_on_air;
    hooks.key = flex_key;

    if (out)
    {
        hooks.prepare = flex_prepare;
        hooks.over = flex_over;
        pr->sound_ready = flex_ready;
        pr->sound = srv.flex[i];
    }

    radio_set_hooks(srv.radio[i], &hooks);
    return true;
}

static bool open_audio(int i, struct proto_radio *pr)
{
    const struct radio_config *cfg = &srv.cfg->radio[i];
    struct audio_device *d = &srv.audio.device[i];
    int slice = flex_slice(cfg->model);
    bool in = is_radio(cfg->audio_in);
    bool out = is_radio(cfg->audio_out);

    if ((in || out) && slice < 0)
    {
        log_msg(LOG_ERROR, "audio = radio is only for a FlexRadio with one of "
                "the SmartSDR models");
        return false;
    }

    if ((in || out) && ((!in && cfg->audio_in[0])
                        || (!out && cfg->audio_out[0])))
    {
        log_msg(LOG_ERROR, "audio_in and audio_out must both be the radio, or "
                "neither");
        return false;
    }

    if (slice >= 0 && !open_flex(i, pr, slice))
    {
        return false;
    }

    if (in || out)
    {
        srv.pipe[i] = flex_pipe(srv.flex[i]);
    }
    else if (cfg->audio_in[0] || cfg->audio_out[0])
    {
        srv.sound[i] = sound_create(cfg->audio_in, cfg->audio_out, on_news,
                                    NULL);

        if (!srv.sound[i])
        {
            log_msg(LOG_ERROR, "can't start the sound devices");
            return false;
        }

        srv.pipe[i] = sound_pipe(srv.sound[i]);

        if (cfg->audio_out[0])
        {
            pr->sound_ready = sound_ready;
            pr->sound = srv.sound[i];
            pr->data_only = cfg->tx_modes == TX_MODES_DATA
                            || (cfg->tx_modes == TX_MODES_AUTO
                                && sound_is_dax(cfg->audio_out));

            if (pr->data_only)
            {
                log_msg(LOG_INFO, "sound: a program's audio is transmitted "
                        "only in data modes (see tx_modes)");
            }
        }
    }
    else
    {
        return true;
    }

    d->ctx = srv.pipe[i];
    d->read = pipe_read;
    d->tx_start = pipe_tx_start;
    d->tx_stop = pipe_tx_stop;
    d->write = pipe_write;
    d->played = pipe_played;
    srv.proto.audio = &srv.audio;
    return true;
}

static bool open_radios(void)
{
    char err[256];
    int i;

    for (i = 0; i < srv.cfg->n_radios; i++)
    {
        struct proto_radio pr = { 0 };

        srv.radio[i] = radio_create(&srv.cfg->radio[i], on_news, NULL, err,
                                    sizeof(err));

        if (!srv.radio[i])
        {
            log_msg(LOG_ERROR, "%s", err);
            return false;
        }

        radio_get_info(srv.radio[i], &srv.info[i]);
        pr.info = &srv.info[i];
        pr.state = radio_state(srv.radio[i]);
        pr.submit = submit;
        pr.ctx = srv.radio[i];

        if (!open_audio(i, &pr))
        {
            return false;
        }

        proto_add_radio(&srv.proto, &pr);
    }

    return true;
}

static bool open_network(void)
{
    struct lws_context_creation_info info;
    const char *listen = srv.cfg->listen;

    memset(&info, 0, sizeof(info));
    info.port = srv.cfg->port;
    info.protocols = protocols;
    info.options = LWS_SERVER_OPTION_FAIL_UPON_UNABLE_TO_BIND;
    info.gid = (gid_t) - 1;
    info.uid = (uid_t) - 1;

    if (strcasecmp(listen, "local") == 0)
    {
        info.iface = "127.0.0.1";
    }
    else if (strcasecmp(listen, "all") != 0)
    {
        info.iface = listen;
    }

#if !defined(LWS_WITH_IPV6)
    /* As built for MSYS2. It would only write a line and not listen. */
    if (strchr(listen, ':'))
    {
        log_msg(LOG_ERROR, "can't listen on %s: libwebsockets was built "
                "without IPv6", listen);
        return false;
    }
#endif

    lws_set_log_level(LLL_ERR | LLL_WARN, library_log);
    srv.context = lws_create_context(&info);

    if (!srv.context)
    {
        log_msg(LOG_ERROR, "can't listen on port %d (%s). Is another program "
                "using it, or tcid already running?", srv.cfg->port, listen);
        return false;
    }

    /* "localhost" is two addresses, and some programs (WSJT-X) try only the
     * first, which is often this one. A computer may do without IPv6. */
    if (strcasecmp(listen, "local") == 0)
    {
        bool ok = false;

#if defined(LWS_WITH_IPV6)
        info.iface = "::1";
        info.vhost_name = "ipv6";
        ok = lws_create_vhost(srv.context, &info) != NULL;
#endif

        if (!ok)
        {
            log_msg(LOG_INFO, "not listening on ::1: use 127.0.0.1 instead of "
                    "localhost if a program can't connect");
        }
    }

    log_msg(LOG_INFO, "listening on port %d (%s)", srv.cfg->port,
            strcasecmp(listen, "local") == 0 ? "this computer only" : listen);
    return true;
}

bool server_run(const struct config *cfg)
{
    struct lws_context *context;
    bool ok;
    int i;

    memset(&srv, 0, sizeof(srv));
    srv.cfg = cfg;
    srv.link_timeout_ms = cfg->link_timeout_s * 1000;
    proto_init(&srv.proto, send_text, NULL);
    srv.proto.tune_limit_ms = cfg->tune_limit_s * 1000;
    audio_init(&srv.audio, send_audio, NULL);

    ok = open_radios() && open_network();

    for (i = 0; ok && i < srv.proto.n_radios; i++)
    {
        ok = radio_start(srv.radio[i]);
    }

    if (ok)
    {
        lws_sul_schedule(srv.context, 0, &srv.timer, tick, 1);

        while (!stop_requested && lws_service(srv.context, 0) >= 0)
        {
        }

        log_msg(LOG_INFO, "stopping");
    }

    /* The radios first: they unkey. They may still call on_news(), so the
     * network goes after them. */
    for (i = 0; i < MAX_RADIOS; i++)
    {
        radio_destroy(srv.radio[i]);
        sound_destroy(srv.sound[i]);
        flex_destroy(srv.flex[i]);
    }

    /* Clients that leave from here on have no radio to unkey. */
    srv.proto.n_radios = 0;
    srv.proto.audio = NULL;
    txlock_init(&srv.proto.tx);
    context = srv.context;

    if (context)
    {
        lws_sul_cancel(&srv.timer);
        lws_context_destroy(context);
    }

    return ok;
}

void server_stop(void)
{
    stop_requested = 1;

    if (srv.context)
    {
        lws_cancel_service(srv.context);
    }
}
