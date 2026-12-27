/*
 * state.c - the last known value of everything tcid reports about a radio
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "state.h"

#include <string.h>

_Static_assert(P_COUNT <= 32, "the dirty mask holds 32 parameters");

void rstate_init(struct rstate *s)
{
    memset(s, 0, sizeof(*s));
    pthread_mutex_init(&s->lock, NULL);
}

void rstate_destroy(struct rstate *s)
{
    pthread_mutex_destroy(&s->lock);
}

bool rstate_set(struct rstate *s, enum param p, int64_t a, int64_t b)
{
    struct pval *v = &s->v[p];
    bool changed;

    pthread_mutex_lock(&s->lock);
    changed = !v->known || v->a != a || v->b != b;

    if (changed)
    {
        v->known = true;
        v->a = a;
        v->b = b;
        s->dirty |= P_BIT(p);
    }

    pthread_mutex_unlock(&s->lock);
    return changed;
}

void rstate_forget(struct rstate *s, enum param p)
{
    pthread_mutex_lock(&s->lock);
    s->v[p].known = false;
    s->dirty &= ~P_BIT(p);
    pthread_mutex_unlock(&s->lock);
}

struct pval rstate_get(struct rstate *s, enum param p)
{
    struct pval v;

    pthread_mutex_lock(&s->lock);
    v = s->v[p];
    pthread_mutex_unlock(&s->lock);
    return v;
}

bool rstate_on(struct rstate *s, enum param p)
{
    struct pval v = rstate_get(s, p);

    return v.known && v.a != 0;
}

bool rstate_is_dirty(struct rstate *s, enum param p)
{
    bool dirty;

    pthread_mutex_lock(&s->lock);
    dirty = (s->dirty & P_BIT(p)) != 0;
    pthread_mutex_unlock(&s->lock);
    return dirty;
}

uint32_t rstate_take_dirty(struct rstate *s)
{
    uint32_t dirty;

    pthread_mutex_lock(&s->lock);
    dirty = s->dirty;
    s->dirty = 0;
    pthread_mutex_unlock(&s->lock);
    return dirty;
}
