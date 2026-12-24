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

/* Whether slow play starts from a stopped deck. A Samsung camcorder takes the command there, says it plays
 * slowly and sends no picture; from PLAY it works. So slow play is tried first, and if no picture comes for
 * PIN_SLOWSTART_WAIT_S, PLAY goes out and the slow one once pictures arrive; from then on always that way. */
#define PIN_SLOWSTART_WAIT_S 7.0    /* from the deck taking the command; a deck threads the tape for 3 to 5 s */
/* The same at the start of the tape, whose first seconds can be blank, and some decks send nothing then (a
 * black frame counts as a picture): room for about 8 s of blank tape at 1/3. */
#define PIN_SLOWSTART_WAIT_START_S 30.0
#define PIN_SLOWSTART_PLAY 0x75     /* PLAY FORWARD */

typedef enum {
    PIN_SLOWSTART_FROM_STOP = 0,    /* stopped, winding, or not known */
    PIN_SLOWSTART_FROM_PLAY,        /* playing: slow play at once */
    PIN_SLOWSTART_FROM_SEARCH,      /* a PLAY search or reverse: always PLAY first, on every deck. Slow play straight
                                     * from a reverse search hung the Samsung: "paused", it refused every command,
                                     * STOP too, until it was switched off (twice, 2026-12-24) */
} pin_slowstart_from_t;

typedef struct {
    int no_stop;            /* learned: it does not start slowly from stop */
    int phase;              /* 0 idle, 1 slow play sent from stop, 2 PLAY sent, slow play follows */
    unsigned op;            /* the slow operand wanted */
    double t;               /* the command of the phase was taken */
    double wait_s;
} pin_slowstart_t;

/* A zeroed pin_slowstart_t begins; kept for as long as the deck is the same. */

/* Slow play op is wanted; from: what the deck does now; at_start: the tape was rewound. The PLAY operand to
 * send: op, or PIN_SLOWSTART_PLAY. */
unsigned pin_slowstart_play(pin_slowstart_t *t, unsigned op, pin_slowstart_from_t from, int at_start, double now);
/* Another transport command went out, or the one of the phase failed. */
void pin_slowstart_stop(pin_slowstart_t *t);
/* Every tick; cmd_busy: a transport command is not answered yet; frame_t: when the last frame came (0 none).
 * The PLAY operand to send now, 0 none. */
unsigned pin_slowstart_tick(pin_slowstart_t *t, double now, int cmd_busy, double frame_t);

#ifdef __cplusplus
}
#endif

#endif /* PIN_SLOWTRY_H */
