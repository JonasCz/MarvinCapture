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

#include "marvin_sink.h"
#include "sinks_internal.h"

marvin_sink_t *marvin_sink_create(marvin_format_t format)
{
    switch (format) {
    case MARVIN_FMT_ANALOG_AVI:
        return sink_avi_create();
    case MARVIN_FMT_ANALOG_FFV1_MKV:
        return sink_ffv1_create();
    case MARVIN_FMT_DV_RAW:
    case MARVIN_FMT_HDV_TS:
        return sink_raw_create();
    case MARVIN_FMT_DV_AVI:
    case MARVIN_FMT_DV_MOV:
        return sink_rewrap_create(format);
    case MARVIN_FMT_HDV_MOV:
    case MARVIN_FMT_HDV_MKV:
    case MARVIN_FMT_HDV_TS_REPAIR:
        return sink_hdvmux_create(format);
    case MARVIN_FMT_ANALOG_H264_MKV:
    case MARVIN_FMT_ANALOG_HEVC_MKV:
    case MARVIN_FMT_DV_H264_MKV:
    case MARVIN_FMT_DV_HEVC_MKV:
        return sink_hwenc_create(format);
    default:
        return NULL;
    }
}

marvin_sink_t *marvin_sink_create_stdout(marvin_kind_t kind)
{
    switch (kind) {
    case MARVIN_KIND_ANALOG:
        return sink_nut_create();
    case MARVIN_KIND_DV:
    case MARVIN_KIND_HDV:
        return sink_raw_create();
    default:
        return NULL;
    }
}
