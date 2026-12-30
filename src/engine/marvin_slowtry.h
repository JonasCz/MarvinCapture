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
 * capture at any speed): one that is refused, does not move the tape or plays it at normal speed is out. So is one in which
 * the deck re-encodes the picture: it is another one than the tape's, and nothing tells its damaged blocks from good ones.
 * One without any damage ends the trial, once the faster ones were tried: the slower ones cannot beat it. One that is already worse than another,
 * even if the rest of its sample were clean, is left at once (it spoils what the capture gets meanwhile). Then the best
 * is taken, or the fastest of those similar to it.
 *
 * Judged is what the file gets: tape frames after dv_slow.h made one of their copies (a slower mode has more of them).
 * Picture and sound have a share of damaged blocks each: the sound is 6 % of the blocks, so in one share for both
 * a lost track (8 % of the sound) hid as 0.5 %. The worst tape frame of the sample does not count: a dropout costs a
 * whole frame, 5 % of a sample of 20, and hits any mode.
 *   best     the smallest sum of the two shares
 *   similar  in picture and in sound each at most MARVIN_SLOWTRY_NEAR more damage than the best, or half as much
 *            again. Measured over any 20 tape frames (docs/slow-play.md): a mode that reads well has up to 0.5 % by
 *            chance, one audio block lost in every frame is 0.9 %; a mode that loses a track has 5.7 to 8.3 %.
 *
 * The mode chosen read one stretch of tape well; a worse one can need another. So a retry whose re-read in that mode
 * leaves damage reads the section in the others too (marvin_retry.h), which this measures on the way where they are not
 * known yet (marvin_slowtry_probe()), and the mode that did better there is the chosen one from then on (marvin_slowtry_take()).
 */

#ifndef MARVIN_SLOWTRY_H
#define MARVIN_SLOWTRY_H

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_SLOWTRY_MODES 7
#define MARVIN_SLOWTRY_NEAR 0.0075
#define MARVIN_SLOWTRY_REENCODES 2
enum { MARVIN_SLOWTRY_VIDEO = 0, MARVIN_SLOWTRY_AUDIO, MARVIN_SLOWTRY_KINDS };

typedef enum {
    MARVIN_SLOWTRY_NONE = 0,
    MARVIN_SLOWTRY_SEND,    /* send PLAY marvin_slowtry_operand(), then marvin_slowtry_sent() */
    MARVIN_SLOWTRY_TAKEN,   /* the one that plays is it */
    MARVIN_SLOWTRY_NORMAL,  /* the deck has no usable one: play normally */
    MARVIN_SLOWTRY_OUT,     /* the one probed is refused or stands still: another one */
} marvin_slowtry_action_t;

/* A tape frame as it goes into the file: its damaged DIF blocks and all of them. What is not sound is VIDEO. */
typedef struct {
    unsigned bad[MARVIN_SLOWTRY_KINDS], blocks[MARVIN_SLOWTRY_KINDS];
    int reencoded;          /* by the deck, which does not at normal speed */
} marvin_slowtry_tape_t;

typedef struct {
    int tried;              /* modes done with */
    int chosen;             /* index + 1, 0 none yet */
    int first;              /* index + 1 of the mode tried first (marvin_slowtry_start()), 0 the fastest */
    int first_clean;        /* that one had no damage: only faster ones can still be better */
    int probe;              /* index + 1 of another mode in use for one re-read, 0 none */
    int measuring;
    double sent_t;
    int raw, tape, moved;   /* frames measured: as they came, of the tape; tape frames before that */
    int raw_fresh;          /* raw when the last tape frame began */
    int judged;             /* tape frames with all their copies in it */
    int reenc;              /* ... of these re-encoded */
    double bad[MARVIN_SLOWTRY_KINDS], blocks[MARVIN_SLOWTRY_KINDS];
    double worst[MARVIN_SLOWTRY_KINDS], worst_blocks[MARVIN_SLOWTRY_KINDS];  /* the frame with the most damage */
    double speed[MARVIN_SLOWTRY_MODES];                 /* 0: not usable, or not tried */
    int out[MARVIN_SLOWTRY_MODES];                      /* tried and not usable: 1, or MARVIN_SLOWTRY_REENCODES */
    double share[MARVIN_SLOWTRY_MODES][MARVIN_SLOWTRY_KINDS]; /* damaged, without the worst frame */
} marvin_slowtry_t;

/* A zeroed marvin_slowtry_t begins; it is kept for as long as the deck is the same, and each capture starts a trial again. */

/* The PLAY operand to use now (0x37 .. 0x31), 0 when none is left: the probe's, the one chosen, the next to try. */
unsigned marvin_slowtry_operand(const marvin_slowtry_t *t);
/* It was sent: measure, unless it is chosen already. */
void marvin_slowtry_sent(marvin_slowtry_t *t, double now);
/* Another transport command went out. */
void marvin_slowtry_stop(marvin_slowtry_t *t);
/* The deck refused it. */
marvin_slowtry_action_t marvin_slowtry_refused(marvin_slowtry_t *t);
/* A frame came; fresh: the first copy of a tape frame; done: the tape frame that is complete with it (the one
 * before), NULL if none. */
marvin_slowtry_action_t marvin_slowtry_frame(marvin_slowtry_t *t, double now, int fresh, const marvin_slowtry_tape_t *done);
/* From now on mode i (0 .. MARVIN_SLOWTRY_MODES - 1), for one re-read; -1: the one chosen again. */
void marvin_slowtry_probe(marvin_slowtry_t *t, int i);
/* Mode i is the one chosen from now on. */
void marvin_slowtry_take(marvin_slowtry_t *t, int i);
/* A trial from the start again, with mode i first (it read best before; -1: none did). Which one reads best depends on the tape, so it is
 * only where to begin: the capture has a good mode at once most likely, and the trial still finds a better or a faster one. */
void marvin_slowtry_start(marvin_slowtry_t *t, int i);
/* The k-th mode of the trial (0 .. tried - 1 are done with). */
int marvin_slowtry_mode(const marvin_slowtry_t *t, int k);
/* How fast mode i plays: 0.33 ..., 0 not known, -1 not usable. */
double marvin_slowtry_speed(const marvin_slowtry_t *t, int i);
/* "slow-fwd-1" ... of an operand. */
const char *marvin_slowtry_name(unsigned operand);

/* Whether slow play starts from a stopped deck. A Samsung camcorder takes the command there, says it plays
 * slowly and sends no picture; from PLAY it works. So slow play is tried first, and if no picture comes for
 * MARVIN_SLOWSTART_WAIT_S, PLAY goes out and the slow one once pictures arrive; from then on always that way. */
#define MARVIN_SLOWSTART_WAIT_S 7.0  /* from the deck taking the command; a deck threads the tape for 3 to 5 s */
/* The same at the start of the tape, whose first seconds can be blank, and some decks send nothing then (a
 * black frame counts as a picture): room for about 8 s of blank tape at 1/3. */
#define MARVIN_SLOWSTART_WAIT_START_S 30.0
#define MARVIN_SLOWSTART_PLAY 0x75  /* PLAY FORWARD */

typedef enum {
    MARVIN_SLOWSTART_FROM_STOP = 0, /* stopped, winding, or not known */
    MARVIN_SLOWSTART_FROM_PLAY,     /* playing: slow play at once */
    MARVIN_SLOWSTART_FROM_SEARCH,   /* a PLAY search or reverse: always PLAY first, on every deck. Slow play straight
                                     * from a reverse search hung the Samsung: "paused", it refused every command,
                                     * STOP too, until it was switched off (twice, 2026-12-24) */
} marvin_slowstart_from_t;

typedef struct {
    int no_stop;            /* learned: it does not start slowly from stop */
    int phase;              /* 0 idle, 1 slow play sent from stop, 2 PLAY sent, slow play follows */
    unsigned op;            /* the slow operand wanted */
    double t;               /* the command of the phase was taken */
    double wait_s;
} marvin_slowstart_t;

/* A zeroed marvin_slowstart_t begins; kept for as long as the deck is the same. */

/* Slow play op is wanted; from: what the deck does now; at_start: the tape was rewound. The PLAY operand to
 * send: op, or MARVIN_SLOWSTART_PLAY. */
unsigned marvin_slowstart_play(marvin_slowstart_t *t, unsigned op, marvin_slowstart_from_t from, int at_start, double now);
/* Another transport command went out, or the one of the phase failed. */
void marvin_slowstart_stop(marvin_slowstart_t *t);
/* Every tick; cmd_busy: a transport command is not answered yet; frame_t: when the last frame came (0 none).
 * The PLAY operand to send now, 0 none. */
unsigned marvin_slowstart_tick(marvin_slowstart_t *t, double now, int cmd_busy, double frame_t);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_SLOWTRY_H */
