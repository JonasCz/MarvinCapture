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
 * marvin_spool -- a temporary file that never makes its owner wait for the disk.
 *
 * The file is opened, written, read and removed on a thread of the spool's own. A block that is put stays in
 * memory until it is written, however slow the drive (marvin_spool_waiting() says how much that is), and is
 * read back ahead of its use: marvin_spool_want() asks for it, marvin_spool_ready() says whether it is there.
 * The blocks asked for last stay in memory (up to keep_bytes).
 *
 * Reads and writes take turns, so neither holds up the other for long, and go in pieces of up to 4 MB: what is to be
 * written gathers in memory for that, 1.5 s at most.
 *
 * One owner thread. Only marvin_spool_get() of a block that is not ready, and marvin_spool_close(), wait.
 */
#ifndef MARVIN_SPOOL_H
#define MARVIN_SPOOL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct marvin_spool marvin_spool_t;
typedef struct marvin_spool_block marvin_spool_block_t;

/* A file of its own name in dir ("" = the current folder). NULL: no memory or no thread; a file that cannot be
 * created shows in marvin_spool_failed(). */
marvin_spool_t *marvin_spool_open(const char *dir, size_t keep_bytes);
/* Ends the thread (after the read or write it is in) and removes the file. Its blocks are freed before. */
void marvin_spool_close(marvin_spool_t *sp);

/* Takes data (malloc'ed) over. NULL: no memory, data stays the caller's. */
marvin_spool_block_t *marvin_spool_put(marvin_spool_t *sp, uint8_t *data, size_t len);
/* NULL is fine. */
void marvin_spool_free(marvin_spool_block_t *b);

void marvin_spool_want(marvin_spool_t *sp, marvin_spool_block_t *b);
/* 1: get() does not wait (also when the block could not be read back). */
int marvin_spool_ready(marvin_spool_t *sp, marvin_spool_block_t *b);
/* Copies the block out. 0, or -1: it could not be read back. */
int marvin_spool_get(marvin_spool_t *sp, marvin_spool_block_t *b, uint8_t *out);
/* New contents, as long as the old. 0, or -1: no memory, the old stay. */
int marvin_spool_set(marvin_spool_t *sp, marvin_spool_block_t *b, const uint8_t *src);

/* The file could not be created or written: what is in memory stays there, what is in the file is still read. */
int marvin_spool_failed(marvin_spool_t *sp);
/* Bytes put or set that are not in the file yet: in memory. */
size_t marvin_spool_waiting(marvin_spool_t *sp);
/* The size of the file (what is on its way there included). It starts over once no block is left. */
uint64_t marvin_spool_bytes(marvin_spool_t *sp);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_SPOOL_H */
