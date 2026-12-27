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

#include "proto.h"
#include "radio.h"
#include "util.h"

#define TICK_MS        30       /* 4.7, note 7 */
#define FRAME_MAX      4096
#define IN_MAX         65536
#define OUT_MAX        (1024 * 1024)
#define IDLE_PING_MS   20000
#define IDLE_DROP_MS   60000
#define TX_PING_MS     1000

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

/* The client is gone, whether or not its socket is. */
static void leave(struct session *s)
{
    if (s->id)
    {
        proto_disconnect(&srv.proto, s->id);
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
    check_links(now);
    lws_sul_schedule(srv.context, 0, timer, tick, TICK_MS * LWS_US_PER_MS);
}

static void on_radio(void *arg)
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
    s->in = s->out = NULL;
}

static int on_receive(struct lws *wsi, struct session *s, const char *data,
                      size_t len)
{
    char *in;

    s->heard_at = now_ms();

    /* Audio has nowhere to go yet. */
    if (s->closing || lws_frame_is_binary(wsi))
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
        log_msg(LOG_DEBUG, "client %u > %s", s->id, in);
        proto_text(&srv.proto, s->id, in, now_ms());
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

    if (s->out_len || s->want_ping)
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

static bool open_radios(void)
{
    char err[256];
    int i;

    for (i = 0; i < srv.cfg->n_radios; i++)
    {
        struct proto_radio pr;

        srv.radio[i] = radio_create(&srv.cfg->radio[i], on_radio, NULL, err,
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

    lws_set_log_level(LLL_ERR | LLL_WARN, library_log);
    srv.context = lws_create_context(&info);

    if (!srv.context)
    {
        log_msg(LOG_ERROR, "can't listen on port %d (%s). Is another program "
                "using it, or tcid already running?", srv.cfg->port, listen);
        return false;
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

    /* The radios first: they unkey. They may still call on_radio(), so the
     * network goes after them. */
    for (i = 0; i < MAX_RADIOS; i++)
    {
        radio_destroy(srv.radio[i]);
    }

    /* Clients that leave from here on have no radio to unkey. */
    srv.proto.n_radios = 0;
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
