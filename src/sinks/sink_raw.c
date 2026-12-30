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
 * .dv / .ts passthrough: the units byte for byte. The sink itself adds nothing, hence
 * supports_title = 0: a raw .dv has no place for a title, and a raw .m2t / .ts
 * gets its title as a DVB SDT packet the session puts among the units
 * (hdv_emit_psi() in marvin_session.c).
 */

#include "marvin_sink.h"
#include "sinks_internal.h"
#include "../engine/dv_subcode.h"
#include "../core/marvin_log.h"
#include "../core/marvin_fs.h"
#include "marvin_stdout.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    FILE *f;
    uint64_t io_left;         /* bytes the file may still take: the test seam MARVIN_TEST_WRITE_FAIL_AFTER */
    int to_stdout;            /* path "-": marvin_stdout_write(), no file */
    marvin_kind_t kind;
    marvin_sink_status_t st;
    marvin_sink_status_pub_t pub;  /* st as of the last call, for other threads */
} raw_priv_t;

static int is_valid_dv_unit_len(size_t len)
{
    return len == (size_t)DV_SEQ_COUNT_NTSC * DV_SEQ_SIZE ||
           len == (size_t)DV_SEQ_COUNT_PAL * DV_SEQ_SIZE;
}

static marvin_status_t raw_open_call(marvin_sink_t *s, const char *path, const marvin_sink_params_t *params)
{
    raw_priv_t *p = s->priv;
    p->kind = params->kind;
    if (marvin_path_is_stdout(path)) {
        marvin_stdout_prepare();
        p->to_stdout = 1;
        return MARVIN_OK;
    }
    p->f = marvin_fs_fopen(path, "wb");
    if (!p->f) {
        p->st.last_error = MARVIN_ERR_IO;
        return MARVIN_ERR_IO;
    }
    setvbuf(p->f, NULL, _IOFBF, 4 << 20);
    p->io_left = marvin_sink_fault_budget();
    return MARVIN_OK;
}

static marvin_status_t raw_write_unit_call(marvin_sink_t *s, const uint8_t *data, size_t len)
{
    raw_priv_t *p = s->priv;
    if (!p->f && !p->to_stdout)
        return MARVIN_ERR_STATE;

    /* HDV pictures vary in size (a GOP's worth of TS packets); only DV
     * frames have a fixed, checkable size; this is the check marvin_sink.h
     * asks every sink to make. */
    if (p->kind == MARVIN_KIND_DV && !is_valid_dv_unit_len(len)) {
        p->st.units_damaged++;
        marvin_logf(MARVIN_LOG_WARN, "sink_raw: dropping a %zu-byte DV unit (not 10 or 12 whole "
                                "DIF sequences)\n", len);
        return MARVIN_OK;
    }

    if (p->to_stdout) {
        int rc = marvin_stdout_write(data, len);
        if (rc != MARVIN_STDOUT_OK) {
            p->st.pipe_closed = rc == MARVIN_STDOUT_CLOSED;
            p->st.last_error = MARVIN_ERR_IO;
            return MARVIN_ERR_IO;
        }
    } else if (marvin_sink_fault_fwrite(data, len, p->f, &p->io_left) != len) {
        p->st.last_error = MARVIN_ERR_IO;
        return MARVIN_ERR_IO;
    }
    p->st.bytes_written += len;
    p->st.units_written++;
    return MARVIN_OK;
}

static marvin_status_t raw_close(marvin_sink_t *s)
{
    raw_priv_t *p = s->priv;
    marvin_status_t rc = MARVIN_OK;
    if (p->f) {
        if (fclose(p->f) != 0)
            rc = MARVIN_ERR_IO;
        p->f = NULL;
    }
    marvin_sink_status_pub_destroy(&p->pub);
    free(p);
    free(s);
    return rc;
}

static marvin_status_t raw_open(marvin_sink_t *s, const char *path, const marvin_sink_params_t *params)
{
    marvin_status_t r = raw_open_call(s, path, params);
    raw_priv_t *p = s->priv;
    marvin_sink_status_publish(&p->pub, &p->st);
    return r;
}

static marvin_status_t raw_write_unit(marvin_sink_t *s, const uint8_t *data, size_t len)
{
    marvin_status_t r = raw_write_unit_call(s, data, len);
    raw_priv_t *p = s->priv;
    marvin_sink_status_publish(&p->pub, &p->st);
    return r;
}

static void raw_get_status(marvin_sink_t *s, marvin_sink_status_t *out)
{
    raw_priv_t *p = s->priv;
    marvin_sink_status_read(&p->pub, out);
}

marvin_sink_t *sink_raw_create(void)
{
    marvin_sink_t *s = calloc(1, sizeof(*s));
    raw_priv_t *p = calloc(1, sizeof(*p));
    if (!s || !p) {
        free(s);
        free(p);
        return NULL;
    }
    marvin_sink_status_pub_init(&p->pub);
    s->priv = p;
    s->open = raw_open;
    s->write_unit = raw_write_unit;
    s->close = raw_close;
    s->get_status = raw_get_status;
    s->supports_title = 0;
    return s;
}
