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
 * Which slow motion of a deck to use ("Play tape slowly", dv_slow.h). AV/C has slow forward 1 (the
 * fastest) to 6 and "slowest", all optional, and says nothing about the speeds: slow 1 is 1/2 on a
 * Sony, 1/3 on a Canon ZR85 (as all its others), 1/5 on a Panasonic NV-GS17, whose slower ones (1/15) read badly.
 * So they are tried from the fastest on, while the tape plays (what arrives is good for the
 * capture at any speed): one that is refused, does not move the tape or plays it at normal speed is out,
 * one that reads cleanly is taken. If none does (a bad tape), the one with the least damage is.
 */

#ifndef PIN_SLOWTRY_H
#define PIN_SLOWTRY_H

#ifdef __cplusplus
extern "C" {
#endif

#define PIN_SLOWTRY_MODES 7
#define PIN_SLOWTRY_CLEAN 0.02      /* share of bad blocks up to which a mode is taken at once */

typedef enum {
    PIN_SLOWTRY_NONE = 0,
    PIN_SLOWTRY_SEND,       /* send PLAY pin_slowtry_operand(), then pin_slowtry_sent() */
    PIN_SLOWTRY_TAKEN,      /* the one that plays is it */
    PIN_SLOWTRY_NORMAL,     /* the deck has no usable one: play normally */
} pin_slowtry_action_t;

typedef struct {
    int tried;              /* modes done with */
    int chosen;             /* index + 1, 0 none yet */
    int measuring;
    double sent_t;
    int raw, tape, moved;   /* frames measured: as they came, of the tape; tape frames before that */
    double bad, blocks;
    double speed[PIN_SLOWTRY_MODES], share[PIN_SLOWTRY_MODES]; /* speed 0: not usable */
} pin_slowtry_t;

/* A zeroed pin_slowtry_t begins; it is kept for as long as the deck is the same. */

/* The PLAY operand to use now (0x37 .. 0x31), 0 when none is left. */
unsigned pin_slowtry_operand(const pin_slowtry_t *t);
/* It was sent: measure, unless it is chosen already. */
void pin_slowtry_sent(pin_slowtry_t *t, double now);
/* Another transport command went out. */
void pin_slowtry_stop(pin_slowtry_t *t);
/* The deck refused it. */
pin_slowtry_action_t pin_slowtry_refused(pin_slowtry_t *t);
/* A frame came; fresh: the first copy of a tape frame; bad / blocks: its damaged DIF blocks. */
pin_slowtry_action_t pin_slowtry_frame(pin_slowtry_t *t, double now, int fresh, unsigned bad, unsigned blocks);
/* "slow-fwd-1" ... of an operand. */
const char *pin_slowtry_name(unsigned operand);

#ifdef __cplusplus
}
#endif

#endif /* PIN_SLOWTRY_H */
