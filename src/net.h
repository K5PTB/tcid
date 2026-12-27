/*
 * net.h - the little that differs between the systems' sockets
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TCID_NET_H
#define TCID_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#endif

/* Once, before anything else here. */
bool net_start(void);

/* A socket that never blocks, or -1. */
int net_socket(int type);
void net_close(int fd);

/* Did the last call fail only because it would have had to wait? */
bool net_must_wait(void);

/* Waits until one of `n` sockets has something to read, or, with `writing`,
 * takes something. The number that do. */
int net_wait(const int fd[], int n, bool writing, int ms);

/* Has the other side of a TCP connection gone, as far as this one knows? */
bool net_is_closed(int fd);

/* Small packets at once, and a check of an idle connection within seconds. */
void net_tune(int fd);

void sleep_ms(int ms);

#endif
