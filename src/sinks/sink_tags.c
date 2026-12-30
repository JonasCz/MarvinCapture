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

/* The title and the MARVINCAPTURE_* fields of a file (marvin_sink_params_t.title, .tags). */

#include "sinks_internal.h"

#include <libavformat/avformat.h>
#include <libavutil/opt.h>

#include <stdio.h>
#include <string.h>

void marvin_sink_tag_add(marvin_sink_params_t *p, const char *key, const char *value)
{
    if (!p || !key || !value || p->ntags >= MARVIN_SINK_TAGS)
        return;
    marvin_sink_tag_t *t = &p->tags[p->ntags];
    while (*value && (unsigned char)*value <= ' ')
        value++;
    size_t n = strlen(value);
    if (n >= sizeof(t->value)) {
        n = sizeof(t->value) - 1;
        while (n && ((unsigned char)value[n] & 0xc0) == 0x80)
            n--;
    }
    while (n && (unsigned char)value[n - 1] <= ' ')
        n--;
    if (!n)
        return;
    for (size_t i = 0; i < n; i++)
        t->value[i] = (unsigned char)value[i] < ' ' || value[i] == 0x7f ? ' ' : value[i];
    t->value[n] = 0;
    snprintf(t->key, sizeof(t->key), "%s", key);
    p->ntags++;
}

void marvin_sink_tags_comment(const marvin_sink_params_t *p, char *out, size_t cap)
{
    size_t at = 0;
    if (!cap)
        return;
    out[0] = 0;
    for (int i = 0; i < p->ntags; i++) {
        const int n = snprintf(out + at, cap - at, "%s%s=%s", at ? "; " : "", p->tags[i].key, p->tags[i].value);
        if (n < 0 || (size_t)n >= cap - at) {
            out[at] = 0;        /* whole fields only */
            return;
        }
        at += (size_t)n;
    }
}

void marvin_sink_set_metadata(struct AVFormatContext *fmt, const marvin_sink_params_t *p)
{
    const char *name = fmt->oformat ? fmt->oformat->name : "";
    if (p->title[0])
        av_dict_set(&fmt->metadata, "title", p->title, 0);
    if (!p->ntags)
        return;
    if (!strcmp(name, "avi")) {
        char all[MARVIN_SINK_COMMENT_MAX];
        marvin_sink_tags_comment(p, all, sizeof(all));
        av_dict_set(&fmt->metadata, "comment", all, 0);
        return;
    }
    if (!strcmp(name, "mov")) {
        /* Names of one's own need QuickTime's newer kind of metadata (moov/udta/meta, 'mdta'), which FFmpeg then writes instead of the
         * old '(c)nam': the title also by the name Apple's programs look for. */
        if (av_opt_set(fmt->priv_data, "movflags", "+use_metadata_tags", 0) < 0)
            return;             /* they would be dropped silently */
        if (p->title[0])
            av_dict_set(&fmt->metadata, "com.apple.quicktime.title", p->title, 0);
    }
    for (int i = 0; i < p->ntags; i++)
        av_dict_set(&fmt->metadata, p->tags[i].key, p->tags[i].value, 0);
}
