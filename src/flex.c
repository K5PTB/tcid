/*
 * flex.c - a FlexRadio's own network audio, and its real transmit state
 *
 * One thread does all the talking. Commands and status are lines of text
 * over TCP; audio is VITA-49 packets over UDP, 24 kHz. The radio calls it
 * DAX, and sends a slice's audio on the DAX channel set on that slice.
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "flex.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "util.h"

#define TCP_PORT        "4992"
#define VITA_PORT       4991
#define FLEX_RATE       24000
#define SLICES          8
#define CLIENTS         16
#define CONNECT_MS      2000
#define RETRY_MS        2000
#define STREAM_RETRY_MS 1000
#define PING_MS         1000
#define SILENT_MS       3000    /* no answer for this long: gone */
#define PREPARE_MS      1500
#define KEY_MS          1000
#define GOODBYE_MS      500

#define VITA_HEADER     28
#define VITA_TRAILER    0x04000000u
#define CLASS_FLOAT     0x03e3  /* stereo float32 */
#define CLASS_INT16     0x0123  /* mono int16 */
#define TX_FRAMES       128     /* in a packet */
#define TX_AHEAD        4       /* packets sent before they are due */

struct program
{
    uint32_t handle;            /* 0 = none */
    char id[64];
};

enum key
{
    KEY_NONE,
    KEY_OFF,
    KEY_ON
};

struct flex
{
    char host[256];
    int slice;
    bool in;
    bool out;
    struct pipe pipe;
    pthread_t thread;
    bool started;

    pthread_mutex_t lock;
    pthread_cond_t change;
    bool stopping;
    bool want_tx;               /* between flex_prepare() and flex_over() */
    bool tx_ready;              /* the radio takes its audio from tcid */
    bool ready;                 /* connected, and the slice is there */
    bool air_known;
    bool air;
    enum key key;               /* asked for, not sent yet */
    int key_result;             /* 1 = done, 0 = refused, -1 = no answer yet */

    /* The rest belongs to the thread. */
    int tcp;
    int udp;
    struct sockaddr_in radio;
    char in_buf[65536];
    size_t in_len;
    unsigned seq;
    int64_t retry_at;
    int64_t ping_at;
    int64_t heard_at;
    bool complained;
    bool in_use[SLICES];
    int dax[SLICES];            /* channel, 0 = none, -1 = not told yet */
    uint32_t owner[SLICES];     /* the program a slice belongs to */
    int slice_tx[SLICES];       /* it is the one that transmits; -1 = ? */
    struct program program[CLIENTS];
    uint32_t bound;             /* to this program, 0 = none */
    uint32_t binding;
    unsigned bind_seq;
    int64_t bind_retry_at;
    unsigned key_seq;
    int own_channel;            /* set on the slice by tcid, 0 = none */

    uint32_t rx_id;
    int rx_channel;
    unsigned rx_seq;            /* of the command that creates it */
    int64_t rx_retry_at;
    unsigned bye_seq;           /* of the last command of all */
    int rx_count;               /* of the last packet, -1 = none */
    struct resampler up;

    uint32_t tx_id;
    unsigned tx_seq;
    unsigned select_seq;
    bool tx_selected;
    int tx_dax;                 /* transmit audio comes from DAX; -1 = ? */
    unsigned dax_seq;
    bool dax_ours;              /* tcid turned that on */
    int64_t tx_retry_at;
    struct resampler down;
    bool sending;
    int64_t send_from;          /* microseconds */
    int64_t packets;
    int tx_count;
};

static int64_t now_us(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

int flex_slice(int model)
{
    /* RIG_MODEL_SMARTSDR_A to _H */
    return model >= 23005 && model <= 23012 ? model - 23005 : -1;
}

/* ---- the text side ---- */

/* The value of `key` in a status line, as "key=value". */
static bool field(const char *line, const char *key, char *out, size_t size)
{
    size_t len = strlen(key);
    const char *p = line;

    while ((p = strstr(p, key)) != NULL)
    {
        if (p > line && p[-1] == ' ' && p[len] == '=')
        {
            size_t n = strcspn(p + len + 1, " ");

            snprintf(out, size, "%.*s", (int) n, p + len + 1);
            return true;
        }

        p += len;
    }

    return false;
}

static bool number_field(const char *line, const char *key, int *out)
{
    char text[32];

    if (!field(line, key, text, sizeof(text)) || !text[0])
    {
        return false;
    }

    *out = atoi(text);
    return true;
}

static void disconnect(struct flex *f, const char *why)
{
    int i;

    if (f->tcp >= 0)
    {
        log_msg(LOG_ERROR, "flex: %s; will keep trying", why);
        close(f->tcp);
        f->tcp = -1;
    }

    f->in_len = 0;
    f->rx_id = f->tx_id = 0;
    f->rx_seq = f->tx_seq = f->select_seq = f->dax_seq = 0;
    f->bind_seq = f->key_seq = 0;
    f->bound = f->binding = 0;
    memset(f->program, 0, sizeof(f->program));
    f->rx_channel = f->own_channel = 0;
    f->tx_selected = false;
    f->tx_dax = -1;
    f->sending = false;
    f->retry_at = now_ms() + RETRY_MS;

    for (i = 0; i < SLICES; i++)
    {
        f->in_use[i] = false;
        f->dax[i] = f->slice_tx[i] = -1;
        f->owner[i] = 0;
    }

    pthread_mutex_lock(&f->lock);
    f->key_result = f->key_result < 0 ? 0 : f->key_result;
    f->ready = f->tx_ready = f->air_known = false;
    pthread_cond_broadcast(&f->change);
    pthread_mutex_unlock(&f->lock);
}

/* Returns the command's number, for its answer. */
static unsigned command(struct flex *f, const char *fmt, ...)
#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
;

static unsigned command(struct flex *f, const char *fmt, ...)
{
    char text[256];
    char line[300];
    va_list ap;
    int n;

    if (f->tcp < 0)
    {
        return 0;
    }

    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    n = snprintf(line, sizeof(line), "C%u|%s\n", ++f->seq, text);

    if (strcmp(text, "ping") != 0)
    {
        log_msg(LOG_DEBUG, "flex < %s", text);
    }

    if (send(f->tcp, line, (size_t) n, 0) != n)
    {
        disconnect(f, "lost the connection to the radio");
        return 0;
    }

    return f->seq;
}

static void on_answer(struct flex *f, const char *line)
{
    char *end;
    unsigned seq = (unsigned) strtoul(line, &end, 10);
    unsigned long code = *end == '|' ? strtoul(end + 1, &end, 16) : 1;
    const char *body = *end == '|' ? end + 1 : "";

    f->heard_at = now_ms();

    if (code)
    {
        log_msg(LOG_DEBUG, "flex > command %u refused: %lX %s", seq, code,
                body);
    }

    if (!seq)
    {
        return;
    }

    if (seq == f->bye_seq)
    {
        f->bye_seq = 0;
    }
    else if (seq == f->rx_seq)
    {
        f->rx_seq = 0;
        f->rx_id = code ? 0 : (uint32_t) strtoul(body, NULL, 16);
        f->rx_count = -1;
        resample_init(&f->up, FLEX_RATE, SOUND_RATE);

        if (f->rx_id)
        {
            log_msg(LOG_INFO, "flex: receiving slice %c, DAX channel %d",
                    'A' + f->slice, f->rx_channel);
        }
        else
        {
            log_msg(LOG_ERROR, "flex: the radio refused its audio (%lX)",
                    code);
            f->rx_channel = 0;
            f->rx_retry_at = now_ms() + STREAM_RETRY_MS;
        }
    }
    else if (seq == f->tx_seq)
    {
        f->tx_seq = 0;
        f->tx_id = code ? 0 : (uint32_t) strtoul(body, NULL, 16);

        if (!f->tx_id)
        {
            log_msg(LOG_ERROR, "flex: the radio refused a stream for transmit "
                    "audio (%lX)", code);
            f->tx_retry_at = now_ms() + STREAM_RETRY_MS;
        }
    }
    else if (seq == f->bind_seq)
    {
        f->bind_seq = 0;
        f->bound = code ? 0 : f->binding;

        /* What was heard before was about the blank set. */
        f->tx_dax = -1;

        if (f->bound)
        {
            command(f, "sub tx all");
        }
        else
        {
            log_msg(LOG_ERROR, "flex: the radio didn't let tcid join the "
                    "program that has slice %c (%lX)", 'A' + f->slice, code);
            f->bind_retry_at = now_ms() + STREAM_RETRY_MS;
        }
    }
    else if (seq == f->key_seq)
    {
        f->key_seq = 0;
        pthread_mutex_lock(&f->lock);
        f->key_result = !code;
        pthread_cond_broadcast(&f->change);
        pthread_mutex_unlock(&f->lock);
    }
    else if (seq == f->select_seq)
    {
        f->select_seq = 0;
        f->tx_selected = !code;
        f->tx_retry_at = code ? now_ms() + STREAM_RETRY_MS : 0;
    }
    else if (seq == f->dax_seq)
    {
        /* The radio doesn't always send a status to whoever made a change. */
        f->dax_seq = 0;
        f->tx_dax = code ? 0 : 1;
        f->dax_ours = f->dax_ours && !code;
        f->tx_retry_at = code ? now_ms() + STREAM_RETRY_MS : f->tx_retry_at;
    }
}

static void on_program(struct flex *f, const char *line)
{
    uint32_t handle = (uint32_t) strtoul(line + 7, NULL, 16);
    struct program *spare = NULL;
    struct program *p = NULL;
    int i;

    for (i = 0; i < CLIENTS; i++)
    {
        if (f->program[i].handle == handle)
        {
            p = &f->program[i];
        }
        else if (!f->program[i].handle)
        {
            spare = &f->program[i];
        }
    }

    if (strstr(line, " disconnected"))
    {
        if (p)
        {
            p->handle = 0;
        }

        f->bound = f->bound == handle ? 0 : f->bound;
    }
    else if (handle && (p || (p = spare) != NULL))
    {
        p->handle = handle;
        field(line, "client_id", p->id, sizeof(p->id));
    }
}

static void on_status(struct flex *f, const char *line)
{
    char text[64];
    int n;
    int at = 0;

    if (sscanf(line, "slice %d%n", &n, &at) == 1 && at && n >= 0 && n < SLICES)
    {
        int v;

        /* Any news of a slice means it is there, unless it says otherwise. */
        f->in_use[n] = !number_field(line, "in_use", &v) || v != 0;

        if (field(line, "client_handle", text, sizeof(text)))
        {
            f->owner[n] = (uint32_t) strtoul(text, NULL, 16);
        }

        number_field(line, "tx", &f->slice_tx[n]);

        if (!f->in_use[n])
        {
            f->dax[n] = f->slice_tx[n] = -1;
            f->owner[n] = 0;
        }
        else if (number_field(line, "dax", &v))
        {
            f->dax[n] = v;

            if (n == f->slice && v != f->own_channel)
            {
                f->own_channel = 0;     /* someone else's choice now */
            }
        }
    }
    else if (strncmp(line, "client 0x", 9) == 0)
    {
        on_program(f, line);
    }
    else if (strncmp(line, "interlock ", 10) == 0
             && field(line, "state", text, sizeof(text)))
    {
        bool on = strcmp(text, "TRANSMITTING") == 0
                  || strstr(text, "REQUESTED") != NULL;

        pthread_mutex_lock(&f->lock);
        f->air_known = true;
        f->air = on;
        pthread_mutex_unlock(&f->lock);
    }
    else if (strncmp(line, "transmit ", 9) == 0
             && strncmp(line + 9, "band ", 5) != 0)
    {
        number_field(line, "dax", &f->tx_dax);
    }
    else if (strncmp(line, "stream 0x", 9) == 0)
    {
        uint32_t id = (uint32_t) strtoul(line + 7, NULL, 16);
        bool removed = strstr(line, " removed") != NULL;

        if (id && id == f->rx_id && removed)
        {
            f->rx_id = 0;
            f->rx_channel = 0;
            f->rx_retry_at = now_ms() + STREAM_RETRY_MS;
        }
        else if (id && id == f->tx_id && removed)
        {
            f->tx_id = 0;
            f->tx_selected = false;
        }
        else if (id && id == f->tx_id && number_field(line, "tx", &n))
        {
            f->tx_selected = n != 0;
        }
    }
}

static void on_line(struct flex *f, const char *line)
{
    if (line[0] == 'R')
    {
        on_answer(f, line + 1);
    }
    else if (line[0] == 'S' && (line = strchr(line, '|')) != NULL)
    {
        on_status(f, line + 1);
    }
}

static void read_text(struct flex *f)
{
    ssize_t n = recv(f->tcp, f->in_buf + f->in_len,
                     sizeof(f->in_buf) - f->in_len - 1, MSG_DONTWAIT);
    char *line = f->in_buf;
    char *end;

    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK
                   && errno != EINTR))
    {
        disconnect(f, "the radio closed the connection");
        return;
    }

    if (n < 0)
    {
        return;
    }

    f->in_len += (size_t) n;
    f->in_buf[f->in_len] = '\0';

    while (f->tcp >= 0 && (end = strpbrk(line, "\r\n")) != NULL)
    {
        *end = '\0';
        on_line(f, line);
        line = end + 1;
    }

    if (f->tcp < 0)
    {
        return;
    }

    f->in_len -= (size_t)(line - f->in_buf);
    memmove(f->in_buf, line, f->in_len + 1);

    if (f->in_len >= sizeof(f->in_buf) - 1)
    {
        f->in_len = 0;          /* no line is this long */
    }
}

/* ---- the audio side ---- */

static uint32_t get32(const unsigned char *p)
{
    return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16
           | (uint32_t) p[2] << 8 | p[3];
}

static void put32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char) v;
}

static void deliver(struct flex *f, const float *in, int n)
{
    float high[2 * 1024];

    while (n > 0)
    {
        int k = n < 1024 ? n : 1024;

        pipe_put(&f->pipe, high, resample(&f->up, in, k, high), 1);
        in += k;
        n -= k;
    }
}

static void on_packet(struct flex *f, const unsigned char *p, size_t len)
{
    float mono[1024];
    uint32_t head;
    size_t size;
    int kind;
    int step;
    int n;
    int i;

    if (len < VITA_HEADER)
    {
        return;
    }

    head = get32(p);
    size = (size_t)(head & 0xffff) * 4;
    kind = (int)(get32(p + 12) & 0xffff);

    if (!f->rx_id || get32(p + 4) != f->rx_id || size > len
            || (kind != CLASS_FLOAT && kind != CLASS_INT16))
    {
        return;
    }

    size -= head & VITA_TRAILER ? 4 : 0;

    if (size <= VITA_HEADER)
    {
        return;
    }

    step = kind == CLASS_FLOAT ? 8 : 2;
    n = (int)((size - VITA_HEADER) / (size_t) step);
    n = n > 1024 ? 1024 : n;

    /* Lost packets become silence: what comes after keeps its place in
     * time. */
    i = (int)(head >> 16 & 15);

    if (f->rx_count >= 0 && i != ((f->rx_count + 1) & 15))
    {
        int lost = (i - f->rx_count - 1) & 15;

        memset(mono, 0, sizeof(mono));
        log_msg(LOG_DEBUG, "flex: %d packets lost", lost);

        for (; lost > 0; lost--)
        {
            deliver(f, mono, n);
        }
    }

    f->rx_count = i;

    for (i = 0; i < n; i++)
    {
        const unsigned char *at = p + VITA_HEADER + i * step;

        if (kind == CLASS_FLOAT)
        {
            uint32_t bits = get32(at);  /* the left channel */

            memcpy(&mono[i], &bits, 4);
            mono[i] = isfinite(mono[i]) ? mono[i] : 0.0f;
        }
        else
        {
            mono[i] = (float)(int16_t)(at[0] << 8 | at[1]) / 32768.0f;
        }
    }

    deliver(f, mono, n);
}

static void read_audio(struct flex *f)
{
    unsigned char packet[9000];
    struct sockaddr_in from;
    socklen_t from_len = sizeof(from);
    ssize_t n;
    int i;

    for (i = 0; i < 64; i++, from_len = sizeof(from))
    {
        n = recvfrom(f->udp, packet, sizeof(packet), MSG_DONTWAIT,
                     (struct sockaddr *) &from, &from_len);

        if (n < 0)
        {
            return;
        }

        if (from.sin_addr.s_addr == f->radio.sin_addr.s_addr)
        {
            on_packet(f, packet, (size_t) n);
        }
    }
}

static void send_packet(struct flex *f)
{
    unsigned char packet[VITA_HEADER + 2 * TX_FRAMES] = { 0 };
    uint32_t words = sizeof(packet) / 4;
    float high[2 * TX_FRAMES];
    float low[TX_FRAMES + 1];
    int i;

    pipe_take(&f->pipe, high, 2 * TX_FRAMES);
    resample(&f->down, high, 2 * TX_FRAMES, low);

    /* A data packet with stream and class, and a sample count that nobody
     * fills in. */
    put32(packet, 0x18d00000u | (uint32_t)(f->tx_count & 15) << 16 | words);
    put32(packet + 4, f->tx_id);
    put32(packet + 8, 0x00001c2du);             /* FlexRadio */
    put32(packet + 12, 0x534c0000u | CLASS_INT16);
    f->tx_count++;

    for (i = 0; i < TX_FRAMES; i++)
    {
        long v = lround((double) low[i] * 32767.0);

        v = v > 32767 ? 32767 : v < -32768 ? -32768 : v;
        packet[VITA_HEADER + 2 * i] = (unsigned char)((unsigned long) v >> 8);
        packet[VITA_HEADER + 2 * i + 1] = (unsigned char) v;
    }

    sendto(f->udp, packet, sizeof(packet), 0,
           (const struct sockaddr *) &f->radio, sizeof(f->radio));
}

/* The radio doesn't ask for its audio, so the clock sets the pace. */
static void send_audio(struct flex *f)
{
    int64_t now = now_us();
    int64_t due;

    if (!pipe_active(&f->pipe) || !f->tx_id)
    {
        f->sending = false;
        return;
    }

    if (!f->sending)
    {
        f->sending = true;
        f->send_from = now;
        f->packets = 0;
        resample_init(&f->down, SOUND_RATE, FLEX_RATE);
    }

    due = (now - f->send_from) * FLEX_RATE / TX_FRAMES / 1000000 + TX_AHEAD;

    /* After a long pause of this computer, don't send it all at once. */
    if (due - f->packets > 4 * TX_AHEAD)
    {
        f->packets = due - TX_AHEAD;
    }

    for (; f->packets < due; f->packets++)
    {
        send_packet(f);
    }
}

/* ---- keeping it all in place ---- */

static bool try_connect(struct flex *f)
{
    struct addrinfo hints = { 0 };
    struct addrinfo *found = NULL;
    struct sockaddr_in here;
    socklen_t len = sizeof(here);
    struct pollfd pfd;
    int problem = 0;
    int on = 1;
    int fd;

    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    if (getaddrinfo(f->host, TCP_PORT, &hints, &found) != 0 || !found)
    {
        return false;
    }

    memcpy(&f->radio, found->ai_addr, sizeof(f->radio));
    freeaddrinfo(found);
    fd = socket(AF_INET, SOCK_STREAM, 0);

    if (fd < 0)
    {
        return false;
    }

    fcntl(fd, F_SETFL, O_NONBLOCK);
#ifdef SO_NOSIGPIPE
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif

    if (connect(fd, (struct sockaddr *) &f->radio, sizeof(f->radio)) != 0
            && errno != EINPROGRESS)
    {
        close(fd);
        return false;
    }

    pfd.fd = fd;
    pfd.events = POLLOUT;
    len = sizeof(problem);

    if (poll(&pfd, 1, CONNECT_MS) <= 0
            || getsockopt(fd, SOL_SOCKET, SO_ERROR, &problem, &len) != 0
            || problem)
    {
        close(fd);
        return false;
    }

    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));

    /* Audio comes to the same address, on a port the system picks. */
    if (f->udp >= 0)
    {
        close(f->udp);
    }

    f->udp = socket(AF_INET, SOCK_DGRAM, 0);
    len = sizeof(here);

    if (f->udp < 0 || getsockname(fd, (struct sockaddr *) &here, &len) != 0)
    {
        close(fd);
        return false;
    }

    here.sin_port = 0;
    len = sizeof(here);

    if (bind(f->udp, (struct sockaddr *) &here, len) != 0
            || getsockname(f->udp, (struct sockaddr *) &here, &len) != 0)
    {
        close(fd);
        return false;
    }

    f->radio.sin_port = htons(VITA_PORT);
    f->tcp = fd;
    f->heard_at = f->ping_at = now_ms();
    command(f, "client udpport %d", ntohs(here.sin_port));
    command(f, "sub client all");
    command(f, "sub slice all");
    command(f, "sub tx all");
    log_msg(LOG_INFO, "flex: connected to %s", f->host);
    return f->tcp >= 0;
}

static int free_channel(const struct flex *f)
{
    int ch;
    int i;

    for (ch = 1; ch <= SLICES; ch++)
    {
        for (i = 0; i < SLICES && !(f->in_use[i] && f->dax[i] == ch); i++)
        {
        }

        if (i == SLICES)
        {
            return ch;
        }
    }

    return 0;
}

static void keep_receiving(struct flex *f, int64_t now)
{
    int channel = f->in_use[f->slice] ? f->dax[f->slice] : 0;

    if (!f->in || f->rx_seq || now < f->rx_retry_at)
    {
        return;
    }

    if (f->in_use[f->slice] && channel == 0)
    {
        channel = free_channel(f);

        if (channel)
        {
            command(f, "slice set %d dax=%d", f->slice, channel);
            f->own_channel = f->dax[f->slice] = channel;
        }
    }

    if (f->rx_channel != channel && f->rx_id)
    {
        command(f, "stream remove 0x%x", f->rx_id);
        f->rx_id = 0;
        f->rx_channel = 0;
    }

    if (channel > 0 && !f->rx_id && f->tcp >= 0)
    {
        f->rx_channel = channel;
        f->rx_seq = command(f, "stream create type=dax_rx dax_channel=%d",
                            channel);
    }
}

/* Joins the program the slice belongs to, to transmit with its settings. */
static void keep_bound(struct flex *f, int64_t now)
{
    uint32_t owner = f->in_use[f->slice] ? f->owner[f->slice] : 0;
    int i;

    if (f->bound && f->bound != owner)
    {
        f->bound = 0;
        f->tx_dax = -1;

        if (f->tx_id)
        {
            command(f, "stream remove 0x%x", f->tx_id);
            f->tx_id = 0;
            f->tx_selected = false;
        }
    }

    if (!owner || f->bound || f->bind_seq || now < f->bind_retry_at)
    {
        return;
    }

    for (i = 0; i < CLIENTS; i++)
    {
        if (f->program[i].handle == owner && f->program[i].id[0])
        {
            f->binding = owner;
            f->bind_seq = command(f, "client bind client_id=%s",
                                  f->program[i].id);
            return;
        }
    }
}

static void keep_key(struct flex *f)
{
    enum key key;

    pthread_mutex_lock(&f->lock);
    key = f->key;

    /* Off always goes out; on only as the program that has the slice. */
    if (key == KEY_OFF || (key == KEY_ON && f->bound))
    {
        f->key = KEY_NONE;
    }
    else
    {
        key = KEY_NONE;
    }

    pthread_mutex_unlock(&f->lock);

    if (key == KEY_ON && f->slice_tx[f->slice] != 1)
    {
        command(f, "slice set %d tx=1", f->slice);
    }

    if (key != KEY_NONE)
    {
        f->key_seq = command(f, "xmit %d", key == KEY_ON);
    }
}

/* Before the radio is keyed with a program's audio it has to take its audio
 * from there. Otherwise its microphone would be on the air. */
static void keep_transmitting(struct flex *f, int64_t now)
{
    bool want;
    bool air;

    pthread_mutex_lock(&f->lock);
    want = f->want_tx;
    air = f->air;
    pthread_mutex_unlock(&f->lock);

    if (want && f->bound && now >= f->tx_retry_at)
    {
        if (!f->tx_id && !f->tx_seq)
        {
            f->tx_seq = command(f, "stream create type=dax_tx");
        }

        if (f->tx_id && !f->tx_selected && !f->select_seq)
        {
            f->select_seq = command(f, "stream set 0x%x tx=1", f->tx_id);
        }

        if (f->tx_dax == 0 && !f->dax_seq)
        {
            f->dax_ours = true;
            f->dax_seq = command(f, "transmit set dax=1");
        }
    }
    else if (!want && f->dax_ours && !air && !f->dax_seq && f->tcp >= 0)
    {
        command(f, "transmit set dax=0");
        f->dax_ours = false;
        f->tx_dax = 0;
    }

    pthread_mutex_lock(&f->lock);
    f->ready = f->tcp >= 0 && f->in_use[f->slice];
    f->tx_ready = f->ready && f->bound && f->tx_id && f->tx_selected && f->tx_dax == 1;
    pthread_cond_broadcast(&f->change);
    pthread_mutex_unlock(&f->lock);
}

static void step(struct flex *f)
{
    struct pollfd pfd[2];
    int64_t now = now_ms();

    if (f->tcp < 0)
    {
        if (now >= f->retry_at)
        {
            if (try_connect(f))
            {
                f->complained = false;
                return;
            }

            if (!f->complained)
            {
                log_msg(LOG_ERROR, "flex: can't reach %s; will keep trying",
                        f->host);
                f->complained = true;
            }

            f->retry_at = now_ms() + RETRY_MS;
        }

        poll(NULL, 0, 20);
        return;
    }

    pfd[0].fd = f->tcp;
    pfd[1].fd = f->udp;
    pfd[0].events = pfd[1].events = POLLIN;
    poll(pfd, 2, pipe_active(&f->pipe) ? 2 : 20);
    read_audio(f);
    read_text(f);
    send_audio(f);
    now = now_ms();

    if (f->tcp >= 0 && now - f->heard_at > SILENT_MS)
    {
        disconnect(f, "the radio stopped answering");
    }

    if (f->tcp >= 0 && now >= f->ping_at)
    {
        f->ping_at = now + PING_MS;
        command(f, "ping");
    }

    if (f->tcp >= 0)
    {
        keep_bound(f, now);
        keep_receiving(f, now);
        keep_transmitting(f, now);
        keep_key(f);
    }
}

/* Puts back what tcid changed. The radio drops its streams by itself. */
static void say_goodbye(struct flex *f)
{
    unsigned last = 0;
    int64_t until = now_ms() + GOODBYE_MS;

    if (f->dax_ours)
    {
        last = command(f, "transmit set dax=0");
    }

    if (f->own_channel)
    {
        last = command(f, "slice set %d dax=0", f->slice);
    }

    if (f->rx_id)
    {
        last = command(f, "stream remove 0x%x", f->rx_id);
    }

    if (f->tx_id)
    {
        last = command(f, "stream remove 0x%x", f->tx_id);
    }

    /* Closing with answers still to come could cost the radio the last
     * commands. */
    f->bye_seq = last;

    while (last && f->tcp >= 0 && f->bye_seq && now_ms() < until)
    {
        struct pollfd pfd = { f->tcp, POLLIN, 0 };

        poll(&pfd, 1, 20);
        read_text(f);
    }

    if (f->tcp >= 0)
    {
        close(f->tcp);
    }

    if (f->udp >= 0)
    {
        close(f->udp);
    }
}

static void *flex_thread(void *arg)
{
    struct flex *f = arg;
    bool stop = false;

    while (!stop)
    {
        step(f);
        pthread_mutex_lock(&f->lock);
        stop = f->stopping;
        pthread_mutex_unlock(&f->lock);
    }

    say_goodbye(f);
    return NULL;
}

/* ---- the interface ---- */

struct flex *flex_create(const char *device, int slice, bool in, bool out,
                         void (*notify)(void *), void *arg)
{
    struct flex *f = calloc(1, sizeof(*f));
    int i;

    if (!f)
    {
        return NULL;
    }

    /* Hamlib allows a port after the address, but always uses its own. */
    snprintf(f->host, sizeof(f->host), "%.*s", (int) strcspn(device, ":"),
             device[0] ? device : "127.0.0.1");
    f->slice = slice;
    f->in = in;
    f->out = out;
    f->tcp = f->udp = -1;
    f->tx_dax = -1;

    for (i = 0; i < SLICES; i++)
    {
        f->dax[i] = f->slice_tx[i] = -1;
    }

    pipe_init(&f->pipe, notify, arg);
    pthread_mutex_init(&f->lock, NULL);
    pthread_cond_init(&f->change, NULL);
    f->started = pthread_create(&f->thread, NULL, flex_thread, f) == 0;

    if (!f->started)
    {
        flex_destroy(f);
        return NULL;
    }

    return f;
}

void flex_destroy(struct flex *f)
{
    if (!f)
    {
        return;
    }

    if (f->started)
    {
        pthread_mutex_lock(&f->lock);
        f->stopping = true;
        pthread_mutex_unlock(&f->lock);
        pthread_join(f->thread, NULL);
    }

    pipe_destroy(&f->pipe);
    pthread_cond_destroy(&f->change);
    pthread_mutex_destroy(&f->lock);
    free(f);
}

struct pipe *flex_pipe(struct flex *f)
{
    return &f->pipe;
}

bool flex_can_send(struct flex *f)
{
    bool ok;

    pthread_mutex_lock(&f->lock);
    ok = f->out && f->ready;
    pthread_mutex_unlock(&f->lock);
    return ok;
}

/* With the lock held: waits a little for news from the thread. */
static void wait_for_change(struct flex *f)
{
    struct timespec ts;

    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 50000000;

    if (ts.tv_nsec >= 1000000000)
    {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000;
    }

    pthread_cond_timedwait(&f->change, &f->lock, &ts);
}

bool flex_prepare(void *arg)
{
    struct flex *f = arg;
    int64_t until = now_ms() + PREPARE_MS;
    bool ok;

    pthread_mutex_lock(&f->lock);
    f->want_tx = true;
    f->tx_ready = false;        /* as of now, not as it was */

    while (!f->tx_ready && now_ms() < until)
    {
        wait_for_change(f);
    }

    ok = f->tx_ready;
    pthread_mutex_unlock(&f->lock);

    if (!ok)
    {
        log_msg(LOG_ERROR, "flex: the radio wouldn't take transmit audio from "
                "tcid; not keyed");
    }

    return ok;
}

bool flex_key(void *arg, bool on)
{
    struct flex *f = arg;
    int64_t until = now_ms() + KEY_MS;
    bool ok;

    pthread_mutex_lock(&f->lock);
    f->key = on ? KEY_ON : KEY_OFF;
    f->key_result = -1;

    while (f->key_result < 0 && now_ms() < until)
    {
        wait_for_change(f);
    }

    ok = f->key_result == 1;

    /* Too late now. An unkey is asked again by whoever wants it. */
    f->key = KEY_NONE;
    pthread_mutex_unlock(&f->lock);

    if (!ok)
    {
        log_msg(on ? LOG_ERROR : LOG_DEBUG, "flex: the radio didn't accept "
                "being %s", on ? "keyed" : "unkeyed");
    }

    return ok;
}

void flex_over(void *arg)
{
    struct flex *f = arg;

    pthread_mutex_lock(&f->lock);
    f->want_tx = false;
    pthread_mutex_unlock(&f->lock);
}

bool flex_on_air(void *arg, bool *on)
{
    struct flex *f = arg;
    bool known;

    pthread_mutex_lock(&f->lock);
    known = f->air_known;
    *on = f->air;
    pthread_mutex_unlock(&f->lock);
    return known;
}
