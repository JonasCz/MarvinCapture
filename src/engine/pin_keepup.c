/* Pinnacle Studio 500-USB open driver
 * Copyright (C) 2026 Jonas Cz.
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU Affero General Public License
 * for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

/* Whether the analog capture's host side keeps up (pin_keepup.h). */

#include "pin_keepup.h"

#include <stdio.h>
#include <string.h>

size_t pin_keepup_ring_bytes(int raw, size_t min_bytes, size_t max_bytes)
{
    uint64_t rate = raw ? PIN_KEEPUP_RATE_ARAW_KBPS : PIN_KEEPUP_RATE_ACAP_KBPS;
    uint64_t b = rate * 1000u * PIN_KEEPUP_STALL_S;
    if (b < min_bytes)
        b = min_bytes;
    if (max_bytes && b > max_bytes)
        b = max_bytes;
    return (size_t)b;
}

void pin_keepup_init(pin_keepup_t *k, size_t cap)
{
    memset(k, 0, sizeof(*k));
    k->cap = cap;
}

pin_keepup_state_t pin_keepup_update(pin_keepup_t *k, uint64_t now_ms, size_t used, unsigned lag_ms, int drained,
                                     uint64_t lost)
{
    k->used = used;
    k->lag_ms = lag_ms;
    if (used > k->max_used)
        k->max_used = used;
    if (lag_ms > k->max_lag_ms)
        k->max_lag_ms = lag_ms;
    if (!k->started) {
        k->started = 1;
        k->win_t0 = now_ms;
        k->win_lag0 = lag_ms;
        k->lost0 = lost;
        k->last_t = now_ms;
        k->chk_t = now_ms;
        k->chk_used = used;
    }
    if (now_ms - k->last_t >= 1000) {
        /* no tick for a second: the run thread itself stalled (the ticks run on it); the fill before
         * says nothing about whether it catches up now */
        k->have_prev = 0;
        k->chk_t = now_ms;
        k->chk_used = used;
    } else if (now_ms - k->chk_t >= 1000) {
        k->chk_prev = k->chk_used;
        k->have_prev = 1;
        k->chk_t = now_ms;
        k->chk_used = used;
    }
    k->last_t = now_ms;
    uint64_t fresh = lost - k->lost0;   /* thrown away since the last tick */
    k->lost0 = lost;
    if (fresh) {
        /* data is gone: a stall longer than the ring holds, or a decoder that fell that far behind */
        k->lost += fresh;
        k->why = 2;
        k->state = PIN_KEEPUP_CANNOT;
        return k->state;
    }
    if (drained) {
        /* caught up: whatever happened before is over */
        k->win_drained = 1;
        k->grew = 0;
        if (k->state != PIN_KEEPUP_OK)
            k->state = PIN_KEEPUP_OK;
    }
    if (k->state == PIN_KEEPUP_CANNOT)
        return k->state;
    uint64_t pct100 = (uint64_t)used * 100u;
    if (k->cap && (pct100 >= (uint64_t)k->cap * PIN_KEEPUP_LOSS_PCT ||
                   (pct100 >= (uint64_t)k->cap * PIN_KEEPUP_FULL_PCT && k->have_prev && used >= k->chk_prev))) {
        k->why = 1;
        k->state = PIN_KEEPUP_CANNOT;
        return k->state;
    }
    if (now_ms - k->win_t0 >= PIN_KEEPUP_WINDOW_MS) {
        if (!k->win_drained && lag_ms >= k->win_lag0 + PIN_KEEPUP_GROW_MS)
            k->grew++;
        else
            k->grew = 0;
        k->win_t0 = now_ms;
        k->win_lag0 = lag_ms;
        k->win_drained = 0;
        if (k->grew >= PIN_KEEPUP_WINDOWS) {
            k->why = 3;
            k->state = PIN_KEEPUP_CANNOT;
            return k->state;
        }
    }
    k->state = (lag_ms >= PIN_KEEPUP_BEHIND_MS || k->grew) ? PIN_KEEPUP_BEHIND : PIN_KEEPUP_OK;
    return k->state;
}

void pin_keepup_why(const pin_keepup_t *k, char *out, size_t cap)
{
    if (!out || !cap)
        return;
    out[0] = 0;
    if (k->state == PIN_KEEPUP_OK)
        return;
    double lag = k->lag_ms / 1000.0;
    unsigned pct = k->cap ? (unsigned)((uint64_t)k->used * 100u / k->cap) : 0;
    if (k->state == PIN_KEEPUP_BEHIND)
        snprintf(out, cap, "%.1f s behind (host buffer %u %% full)", lag, pct);
    else if (k->why == 2)
        snprintf(out, cap, "the host buffer (%.0f MB) overflowed: %llu USB transfer(s) lost",
                 k->cap / 1e6, (unsigned long long)k->lost);
    else if (k->why == 1)
        snprintf(out, cap, "it fell %.1f s behind and the host buffer (%.0f MB) is %u %% full", lag, k->cap / 1e6,
                 pct);
    else
        snprintf(out, cap, "it fell further behind for %u s (%.1f s behind now)",
                 PIN_KEEPUP_WINDOWS * PIN_KEEPUP_WINDOW_MS / 1000u, lag);
}
