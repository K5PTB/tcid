/*
 * txlock.c - who is transmitting, on which radio, for which client
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "txlock.h"

void txlock_init(struct txlock *l)
{
    l->phase = TX_FREE;
    l->kind = TX_PTT;
    l->client = 0;
    l->radio = -1;
}

bool txlock_key(struct txlock *l, unsigned client, int radio,
                enum tx_kind kind, bool on_air)
{
    bool same = l->client == client && l->radio == radio;

    switch (l->phase)
    {
    case TX_FREE:
        if (on_air)
        {
            return false;
        }

        break;

    case TX_KEYING:
    case TX_ON:
        return same && l->kind == kind;

    case TX_UNKEYING:

        /* The radio finishes the unkey before it looks at a later key, so
         * the client that is unkeying may already ask for the next one. */
        if (!same)
        {
            return false;
        }

        break;
    }

    l->phase = TX_KEYING;
    l->kind = kind;
    l->client = client;
    l->radio = radio;
    return true;
}

void txlock_unkey(struct txlock *l, int radio)
{
    if (l->phase != TX_FREE && l->radio == radio)
    {
        l->phase = TX_UNKEYING;
    }
}

void txlock_keyed(struct txlock *l, int radio, bool ok)
{
    if (l->phase != TX_KEYING || l->radio != radio)
    {
        return;
    }

    if (ok)
    {
        l->phase = TX_ON;
    }
    else
    {
        txlock_init(l);
    }
}

void txlock_unkeyed(struct txlock *l, int radio)
{
    if (l->phase == TX_UNKEYING && l->radio == radio)
    {
        txlock_init(l);
    }
}

void txlock_radio_off(struct txlock *l, int radio)
{
    /* Between CW words the radio drops to receive; that isn't the end. */
    if (l->phase == TX_ON && l->kind == TX_PTT && l->radio == radio)
    {
        txlock_init(l);
    }
}

unsigned txlock_owner(const struct txlock *l)
{
    return l->phase == TX_FREE ? 0 : l->client;
}
