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

/*
 * The tape's timecode in the file, as the video stream's "timecode" metadata set before the header is
 * written. FFmpeg's MOV muxer makes a timecode track of it ('tmcd', the number of the first frame).
 * Matroska has no such track: its muxer writes a TIMECODE tag on the video track.
 */

#include "sinks_internal.h"

#include <libavformat/avformat.h>
#include <libavutil/timecode.h>

int marvin_sink_set_timecode(struct AVStream *v, int hh, int mm, int ss, int ff, int drop, int64_t back)
{
    AVRational r = v->avg_frame_rate;
    if (r.num <= 0 || r.den <= 0)
        return -1;
    int fps = (r.num + r.den / 2) / r.den;
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 59 || ff < 0 || ff >= fps)
        return -1;
    /* drop frame exists at 29.97 and 59.94 only */
    drop = drop && r.den == 1001 && fps % 30 == 0;

    AVTimecode tc;
    if (av_timecode_init_from_components(&tc, r, drop ? AV_TIMECODE_FLAG_DROPFRAME : 0, hh, mm, ss,
                                         ff, NULL) < 0)
        return -1;
    int64_t day = 24LL * 3600 * fps;
    if (drop)
        day -= 24LL * 6 * 9 * 2 * (fps / 30);
    tc.start = (int)(((tc.start - back) % day + day) % day);
    char buf[AV_TIMECODE_STR_SIZE];
    av_timecode_make_string(&tc, buf, 0);
    return av_dict_set(&v->metadata, "timecode", buf, 0) < 0 ? -1 : 0;
}
