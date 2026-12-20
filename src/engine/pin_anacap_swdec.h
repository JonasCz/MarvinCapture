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

/* The software video decoder (pin_swdec.h, marvindecode loaded at run time) as pin_anacap's raw
 * frame decoder (araw). Header only, so pinnacle_engine_pure keeps no dependency on the loader
 * (pin_swdec.c lives in the core library); the session includes it where it has the library:
 *
 *   pin_anacap_swdec_t sd;
 *   mcd_config_t mc; lib->config_defaults(&mc) (size set first); mc.input = svideo; mc.y_phase = 0;
 *   if (pin_anacap_swdec_open(&sd, lib, &mc) == 0) cfg.decoder = pin_anacap_swdec_decoder(&sd);
 *   ... pin_anacap_new / feed / finish / free ...
 *   pin_anacap_swdec_close(&sd);
 *
 * y_phase 0: pin_anacap delivers Y first once the phase is known (bytes held before; after the
 * hold limit they go as they came, which the decoder then sees with the phase it has). */

#ifndef PIN_ANACAP_SWDEC_H
#define PIN_ANACAP_SWDEC_H

#include <string.h>

#include "pin_anacap.h"
#include "pin_swdec.h"

typedef struct {
    const pin_swdec_t *lib;
    mcd_decoder_t *d;
    mcd_frame_t f;
} pin_anacap_swdec_t;

static inline int pin_anacap_swdec_push_(void *ctx, const uint8_t *data, size_t len)
{
    pin_anacap_swdec_t *s = (pin_anacap_swdec_t *)ctx;
    return s->lib->push(s->d, data, len) < 0 ? -1 : 0;
}

static inline int pin_anacap_swdec_pull_(void *ctx, pin_anacap_rawframe_t *out)
{
    pin_anacap_swdec_t *s = (pin_anacap_swdec_t *)ctx;
    memset(&s->f, 0, sizeof(s->f));
    s->f.size = sizeof(s->f);
    if (s->lib->pull_frame(s->d, &s->f) != 1)
        return 0;
    out->width = (unsigned)s->f.width;
    out->height = (unsigned)s->f.height;
    out->stride = (unsigned)s->f.width * 2u;
    out->uyvy = s->f.yuyv;
    out->yuyv = 1;
    out->pair_pos = s->f.pair_pos;
    /* the decoder's unlocked frames follow policy.unlocked (V_UNLOCKED); a field it coasted
     * through a missing vertical sync (MCD_FRAME_NO_VLOCK) is a picture */
    out->flags = ((s->f.flags & MCD_FRAME_REPEATED) ? PIN_ANACAP_RF_REPEATED : 0u) |
                 ((s->f.flags & MCD_FRAME_NO_HLOCK) ? PIN_ANACAP_RF_NO_HLOCK : 0u) |
                 ((s->f.flags & MCD_FRAME_UNLOCKED) ? PIN_ANACAP_RF_NO_VLOCK : 0u) |
                 ((s->f.flags & MCD_FRAME_NO_COLOUR) ? PIN_ANACAP_RF_NO_COLOUR : 0u);
    out->stale = (s->f.flags & MCD_FRAME_PARTIAL) ? s->f.stale : NULL;
    return 1;
}

static inline int pin_anacap_swdec_wait_(void *ctx)
{
    pin_anacap_swdec_t *s = (pin_anacap_swdec_t *)ctx;
    return s->lib->wait ? (s->lib->wait(s->d) > 0) : 0;
}

static inline void pin_anacap_swdec_drain_(void *ctx)
{
    pin_anacap_swdec_t *s = (pin_anacap_swdec_t *)ctx;
    s->lib->push(s->d, NULL, 0);
}

/* 0, or -1 when the decoder cannot be made. */
static inline int pin_anacap_swdec_open(pin_anacap_swdec_t *s, const pin_swdec_t *lib, const mcd_config_t *cfg)
{
    memset(s, 0, sizeof(*s));
    s->lib = lib;
    s->d = lib ? lib->create(cfg) : NULL;
    return s->d ? 0 : -1;
}

static inline pin_anacap_decoder_t pin_anacap_swdec_decoder(pin_anacap_swdec_t *s)
{
    pin_anacap_decoder_t d;
    d.ctx = s;
    d.push = pin_anacap_swdec_push_;
    d.pull = pin_anacap_swdec_pull_;
    d.drain = pin_anacap_swdec_drain_;
    d.wait = pin_anacap_swdec_wait_;
    return d;
}

static inline void pin_anacap_swdec_close(pin_anacap_swdec_t *s)
{
    if (s->d)
        s->lib->destroy(s->d);
    s->d = NULL;
}

#endif /* PIN_ANACAP_SWDEC_H */
