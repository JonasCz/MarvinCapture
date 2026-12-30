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
 * marvin_camstore -- what was learned about each camera or deck, kept in a file: cameras.ini, beside settings.ini.
 *
 * It belongs to the camera, not to the capture unit it was on. One section a camera, named by its FireWire GUID
 * ("0000850000123456"), or, where that cannot be right (guid_ok()), by its vendor and model ("model Canon MV890"). One
 * without either is not kept: a vendor's name alone ("Sony") says nothing about how a deck winds. The GUID is written down
 * in every case, as read. A camera not seen before begins with what another of its model taught.
 *
 * Only the MARVIN_CAMSTORE_MAX used last stay: a camera with another GUID at every power-up must not fill the file.
 *
 * What is read is a start, not the truth: the deck model drops it when the deck winds otherwise (marvin_dm_t.unproven).
 */
#ifndef MARVIN_CAMSTORE_H
#define MARVIN_CAMSTORE_H

#include "marvin_deckmodel.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_CAMSTORE_MAX 100

typedef struct {
    uint32_t guid_hi, guid_lo;  /* its bus info block's, 0 0 when it could not be read */
    char vendor[64], model[64]; /* its configuration ROM's texts, "" none */
} marvin_camid_t;

/* Whether a GUID can be a camera's own: not all zeros or ones, in the vendor's part, the chip's, or both. (A vendor
 * part nobody was given is no reason: our own playout's GUID has the unit's serial number there.) */
int marvin_camid_guid_ok(uint32_t hi, uint32_t lo);
/* The camera's section; 0 and "" when nothing tells it from others of its make. */
int marvin_camid_section(const marvin_camid_t *id, char *out, size_t cap);
int marvin_camid_same(const marvin_camid_t *a, const marvin_camid_t *b);

/* Where a load found something. */
enum { MARVIN_CAMSTORE_NONE = 0, MARVIN_CAMSTORE_OWN, MARVIN_CAMSTORE_MODEL /* another camera of the model */ };

/* path: the file. Values out of any deck's range are left out. */
int marvin_camstore_load(const char *path, const marvin_camid_t *id, marvin_dm_learned_t *out);
/* l NULL: forgotten, and nothing is taken from another of the model either. used: "2026-12-30 18:46:47". 0, or -1. */
int marvin_camstore_save(const char *path, const marvin_camid_t *id, const marvin_dm_learned_t *l, const char *used);

/* 1 when anything was measured. */
int marvin_camstore_any(const marvin_dm_learned_t *l);
/* A line for each kind of wind known: "Rewind 48.5x, lands within 6.1 s"; "" for nothing. */
void marvin_camstore_text(const marvin_dm_learned_t *l, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_CAMSTORE_H */
