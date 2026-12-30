/*
 * Pinnacle Studio 500-USB open driver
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

#include "marvin_foldlog.h"

#include <stdio.h>
#include <string.h>

void marvin_fold_time(marvin_fold_times_t *f, unsigned long long now_ms, const uint8_t *key, unsigned len, unsigned ms)
{
    if (len > MARVIN_FOLD_KEY)
        len = MARVIN_FOLD_KEY;
    if (!f->n++)
        f->t0_ms = now_ms;
    int i = 0;
    while (i < f->kinds && (f->kind[i].len != len || (len && memcmp(f->kind[i].key, key, len) != 0)))
        i++;
    marvin_fold_kind_t *k = &f->kind[i];  /* all taken: the last one, for the others */
    if (i == f->kinds && i < MARVIN_FOLD_KINDS) {
        f->kinds++;
        k->len = len;
        if (len)
            memcpy(k->key, key, len);
    }
    if (!k->n || ms < k->min_ms)
        k->min_ms = ms;
    if (ms > k->max_ms)
        k->max_ms = ms;
    k->sum_ms += ms;
    k->n++;
}

int marvin_fold_due(const marvin_fold_times_t *f, unsigned long long now_ms)
{
    return f->n && now_ms - f->t0_ms >= MARVIN_FOLD_EVERY_MS;
}

int marvin_fold_take(marvin_fold_times_t *f, char *out, size_t cap)
{
    size_t o = 0;
    if (cap)
        out[0] = 0;
    for (int i = 0; i <= MARVIN_FOLD_KINDS; i++) {
        const marvin_fold_kind_t *k = &f->kind[i];
        if (!k->n)
            continue;
        char key[3 * MARVIN_FOLD_KEY + 1] = "";
        for (unsigned b = 0; b < k->len; b++)
            snprintf(key + 3 * b, sizeof(key) - 3 * b, "%02x ", k->key[b]);
        int n = snprintf(out + o, cap - o, "%s%sx%u %u/%u/%u ms", o ? ", " : "", i == MARVIN_FOLD_KINDS ? "other " : key,
                         k->n, k->min_ms, (unsigned)((k->sum_ms + k->n / 2) / k->n), k->max_ms);
        if (n < 0 || (size_t)n >= cap - o)
            break;
        o += (size_t)n;
    }
    int any = f->n > 0;
    memset(f, 0, sizeof(*f));
    return any;
}

int marvin_fold_msg(marvin_fold_msgs_t *f, unsigned long long now_ms, const void *id, unsigned *more)
{
    int at = 0;
    *more = 0;
    for (int i = 0; i < MARVIN_FOLD_MSGS; i++) {
        if (f->m[i].id == id) {
            if (now_ms - f->m[i].t_ms < MARVIN_FOLD_EVERY_MS) {
                f->m[i].more++;
                return 0;
            }
            at = i;
            *more = f->m[i].more;
            break;
        }
        /* a new one takes a free place, else that of the one logged longest ago */
        if (f->m[at].id && (!f->m[i].id || f->m[i].t_ms < f->m[at].t_ms))
            at = i;
    }
    f->m[at].id = id;
    f->m[at].t_ms = now_ms;
    f->m[at].more = 0;
    return 1;
}
