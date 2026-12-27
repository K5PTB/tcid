/*
 * net.c - the little that differs between the systems' sockets
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "net.h"

#include <errno.h>
#include <time.h>

#ifdef _WIN32
#include <mmsystem.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#define IDLE_S       5
#define INTERVAL_S   3
#define PROBES       3
#define MAX_WAIT     4

bool net_start(void)
{
#ifdef _WIN32
    WSADATA data;

    /* Windows wakes programs every 16 ms unless asked for better. Audio needs
     * better. */
    timeBeginPeriod(1);
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
#else
    return true;
#endif
}

void net_close(int fd)
{
#ifdef _WIN32
    closesocket((SOCKET) fd);
#else
    close(fd);
#endif
}

int net_socket(int type)
{
#ifdef _WIN32
    /* Windows keeps these numbers small, and Hamlib puts them in an int too. */
    int fd = (int) socket(AF_INET, type, 0);
    u_long on = 1;

    if (fd >= 0)
    {
        ioctlsocket((SOCKET) fd, FIONBIO, &on);
    }
#else
    int fd = socket(AF_INET, type, 0);

    if (fd >= 0)
    {
        fcntl(fd, F_SETFL, O_NONBLOCK);
#ifdef SO_NOSIGPIPE
        {
            int on = 1;

            setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
        }
#endif
    }
#endif

    return fd;
}

bool net_must_wait(void)
{
#ifdef _WIN32
    int e = WSAGetLastError();

    return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS || e == WSAEINTR;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS
           || errno == EINTR;
#endif
}

int net_wait(const int fd[], int n, bool writing, int ms)
{
#ifdef _WIN32
    WSAPOLLFD p[MAX_WAIT];
#else
    struct pollfd p[MAX_WAIT];
#endif
    int i;

    n = n > MAX_WAIT ? MAX_WAIT : n;

    for (i = 0; i < n; i++)
    {
        p[i].fd = fd[i];
        p[i].events = writing ? POLLOUT : POLLIN;
        p[i].revents = 0;
    }

#ifdef _WIN32
    return WSAPoll(p, (ULONG) n, ms);
#else
    return poll(p, (nfds_t) n, ms);
#endif
}

bool net_is_closed(int fd)
{
    char c;
    int n;

    /* Hamlib's sockets do block, so only look when there is something. */
    if (net_wait(&fd, 1, false, 0) <= 0)
    {
        return false;
    }

    n = (int) recv(fd, &c, 1, MSG_PEEK);
    return n == 0 || (n < 0 && !net_must_wait());
}

static void set(int fd, int level, int option, int value)
{
    setsockopt(fd, level, option, (const void *) &value, sizeof(value));
}

void net_tune(int fd)
{
    /* Hamlib may send a command byte by byte. Don't let the system hold the
     * later ones back until the first is acknowledged. */
    set(fd, IPPROTO_TCP, TCP_NODELAY, 1);
    set(fd, SOL_SOCKET, SO_KEEPALIVE, 1);
#if defined(__APPLE__)
    set(fd, IPPROTO_TCP, TCP_KEEPALIVE, IDLE_S);
#elif defined(TCP_KEEPIDLE)
    set(fd, IPPROTO_TCP, TCP_KEEPIDLE, IDLE_S);
#endif
#ifdef TCP_KEEPINTVL
    set(fd, IPPROTO_TCP, TCP_KEEPINTVL, INTERVAL_S);
#endif
#ifdef TCP_KEEPCNT
    set(fd, IPPROTO_TCP, TCP_KEEPCNT, PROBES);
#endif
}

void sleep_ms(int ms)
{
#ifdef _WIN32
    Sleep((DWORD) ms);
#else
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 };

    nanosleep(&ts, NULL);
#endif
}
