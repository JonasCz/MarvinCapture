# Using it: capture, diagnostics, and proving nothing was dropped

## What this version does

- **DV and HDV capture** over FireWire with deck control (rewind, play, stop, retry of bad
  sections, timecode) on every model. It runs on our own FX2 firmware and our own FPGA image
  (`dv`); no Pinnacle firmware or FPGA design is used or shipped. What has not run against a real
  camcorder yet: [handoff/open-items.md](handoff/open-items.md#app-integration).
- **Analog capture** (S-Video, composite) on our own analog images: `acap` (the decoder chip's
  picture) by default, `araw` (raw samples decoded by this program) when "Software" is chosen as
  the decoder (desktop only; phones have acap; PAL, NTSC, NTSC 4.43 and PAL-60, S-Video and composite). The software decoder
  keeps the picture through a tape's damaged or missing vertical sync and treats snow or a blank
  stretch as a sync loss. A frame whose lines were partly lost gets them from
  the frame before; more than half lost, or none at all, shows the frame before; a sync loss shows
  black (the settings file's `[Analog]` keys change this: [cli.md](cli.md#analog-capture)). With the
  hardware decoder, units with analog outputs (Deluxe, 700, 710) also show the input on them
  (loop-through, for a TV; `[Analog] loop_through=0` turns it off). On a
  worn tape whose decoder loses the field order, the fields are still found and kept. While the video
  decoder has lost the vertical sync (tape snow at the start of play, the gap between two recordings,
  the rolling picture of a new recording until it locks), the file shows what it makes ("pass
  through when possible", the default) or the last frame repeated: "While the sync is lost" under
  "Additional options" on the desktop (`--unlocked pass|repeat` on the command line, the
  settings file's `[Analog] unlocked`; an old "black" is taken as repeat). Real pictures on a
  damaged stretch are kept either way. Those frames are counted (in the frame counter's tooltip,
  "without sync" in the capture's summary), so a capture of an input without a signal does not
  look like a clean one.
- **Field order** (analog): "Field order" under "Additional options" (`--field-order tff|bff`) says which
  field starts a frame; the frames are built that way and the file is marked to match. Top field first
  is the default; use bottom field first for DV material (a DV camera or deck on the analog input). It
  cannot be read from the analog signal, and cannot change during a capture.
- **Full frame with blanking** (analog, software decoder): "Full frame with blanking" under "Additional options"
  (`--full-frame on`) records everything the source sends, not only the picture: the horizontal blanking left of it
  and the vertical blanking interval above it (teletext, captions, timecode), as the raw signal without colour. Files
  are 864 x 628 (PAL) or 864 x 528 (NTSC) with the usual picture unchanged inside; ffmpeg's `crop=720:576:144:46`
  (NTSC `crop=720:480:144:38`) cuts it out again. The sync pulses are darker than black and cut off; Contrast 48
  and Brightness 198 bring them into range (and make the picture pale). It cannot change during a capture, and
  `MarvinPlayoutAnalog` does not take such files.
- **Playout is on the command line only** (not in the GUIs yet): `MarvinPlayoutDV FILE` sends
  DV/HDV out over FireWire (the unit as a virtual tape deck, `dvout` image), and
  `MarvinPlayoutAnalog FILE` (or `-` for stdin, `--bars` for colour bars) plays out of the analog outputs
  of the models that have them (MovieBox Deluxe, 700-USB, 710-USB; `aplay` image). See
  [cli.md](cli.md#analog-playout-marvinplayoutanalog).

### FPGA images and firmware

The FX2 firmware is built into the core library. When a device is opened, the core loads it into
the FX2's RAM (the unit's boot EEPROM is never written), then loads the FPGA image the mode needs
(`dv` for DV/HDV capture). Each image file is checked against the core's list of hashes and
refused if it differs. The core looks for the images in this order:

1. the folder set with `marvin_set_firmware_dir()`;
2. the settings key `Paths/firmware_dir`;
3. `firmware/` next to the core library (`marvin-core.dll`, `libmarvin-core.dylib`, `.so`);
4. `firmware/` next to the executable;
5. in a development build, the source tree (`fpga/<image>/out/<name>.rbf`).

The build copies the images that are built into `firmware/` next to the core library
([building.md](building.md#fpga-images)). The macOS app keeps them in
`MarvinCapture.app/Contents/Resources/firmware/` and the Android app in its assets (copied to
its files folder at first start); both point the core at that folder. The shipped images are in
git (`fpga/<design>/out/`), and the installers refuse to build without them. Details of the open path: [startup.md](reference/startup.md).

## Two ways in

Both run on the same core library:

- **The GUI**: `MarvinCaptureGUI.exe` on Windows
  ([gui/windows/README.md](../gui/windows/README.md)) and `MarvinCapture.app` on
  macOS ([gui/macos/README.md](../gui/macos/README.md), in `build/macos-arm64/dist`).
  The two behave the same, the text below applies to both. The macOS app differs
  only where the platform does: a menu bar instead of the "..." menu alone, the Dock
  icon (progress bar, "REC" badge, Start / Stop Capture menu) instead of the
  taskbar button, and the settings file, which it shares with the command-line
  program, at `~/Library/Application Support/PinnacleOSS/settings.ini`.
  Once two or more units have been used, right-clicking the taskbar button or the Dock icon
  lists them under "Recent devices": picking one brings forward the window that has it, or
  opens a new window on it.
  Both have a device list, live preview, deck control, DV/HDV capture with
  scene splitting and the same integrity checks. They remember the window position
  and size, and keep a separate set of settings (output folders and names,
  formats, retry, idle/duration limits, aspect, standard, picture controls and the
  decoder options under "Additional options")
  for each camera/capture unit, keyed by the unit's FireWire GUID, so switching
  device in the list loads that unit's own options (defaults for a new one). They ask before capturing when the output drive has under 25 GB
  free. A deck that ejects on command gets an Eject button next to the
  transport buttons (most camcorders eject by hand and show none). The "..." button
  after it plays the tape at another speed: normal, fast forward 1 to 7 or slow
  play 1 to 7, and the same in reverse; the speeds the deck says it does not have are greyed out. How fast
  each one is depends on the deck, and several may be the same. "Normal speed"
  goes back to normal play. "Manual capture" at another speed records the
  pictures as they come (see "DV error repair" below for a file at normal speed). During a
  capture the deck buttons are disabled; "Manual capture"
  records without touching the tape and "Automatic rewind & capture" drives
  the deck (their stop labels: "Stop capture & continue tape" / "Stop capture
  & stop tape"). While capturing both stop buttons are available, however the
  capture was started: "continue tape" never sends deck Stop, "stop tape"
  always does.
  When the camera stops sending (end of tape, blank tape), or sends only a black
  picture with no sound (DV; such frames are not written), the preview shows
  "No camera or deck signal" and, if the "Stop no signal (min)" option is on,
  "Stopping capture in 5m30s" with a bar running down; the same time is
  appended to the stop button. At zero the capture stops and, for "Automatic
  rewind & capture", so does the tape. The "Stop after (min)" limit counts
  capture time and ends the capture and the tape like the no-signal timeout.
  "Automatic rewind & capture" also ends when the camera leaves PLAY by itself
  after playing the tape for a while (it stops, or rewinds, as camcorders do at
  the end of the tape): the capture stops at once ("the end of the tape was
  reached") and the camera is left alone. A section still being retried there is
  re-read first. Not tested on a camera yet.
- **DV error repair / HDV error repair** (a check box in each tab, its settings behind the gear). The modes:
  - **Retry errors** makes "Automatic rewind & capture" wind back over damaged stretches of tape,
    read them again and keep the best of every read: a lone bad spot at once, a
    damaged stretch in longer goes, holding at most 20 minutes of tape. See [retry.md](retry.md). The only mode for HDV.
  - **Retry errors, with slow play**: the tape plays at normal speed, the damaged stretches are read again in
    slow play.
  - **Slow play whole tape**: some decks read certain tapes much better so, and the file still comes out at
    normal speed. It takes 2 to 15 times as long. The two stop fields then count minutes of tape.
  - **Slow play whole tape, retry errors**: both.

  The modes with slow play are greyed out on a deck without it. The retry has the attempts per section and how
  many seconds around the start, the end and scene changes to leave alone; how far and how to wind back is learned
  as it goes. The time a retry spends winding back counts towards neither limit. **Speed to use for slow play**:
  "Auto" finds the speed the deck reads the tape best at, and tries the others on a section it does not mend; speeds the deck does not have are greyed out. "Manual
  capture" never retries, and for slow play choose the speed in the "..." menu there. See
  [slow-play.md](slow-play.md); in the CLI: `--retry`, `--retry-slow`, `--double-speed --play-mode slow`,
  `--slow-speed`.

On Windows the device needs the WinUSB driver, which the setup installs:
[windows-driver.md](windows-driver.md).

## Metadata in the files

Besides the title, AVI, MOV and MKV files say where they are from. MOV and MKV have fields by these names; AVI has no names of one's own, so all
of them are in its comment (`ICMT`, "MARVINCAPTURE_DECK_GUID=...; ..."). Raw `.dv` and `.m2t` have none.

| Field | What it is |
|---|---|
| `MARVINCAPTURE_DECK_GUID` | DV / HDV: the camera's or deck's FireWire GUID, as read |
| `MARVINCAPTURE_DECK_MANUFACTURER`, `MARVINCAPTURE_DECK_MODEL_NO` | DV / HDV: what it calls itself; left out where it does not say |
| `MARVINCAPTURE_ERROR_RETRY` | DV / HDV: `on` or `off` |
| `MARVINCAPTURE_DEVICE`, `MARVINCAPTURE_DEVICE_SERIAL` | the capture unit |
| `MARVINCAPTURE_INPUT` | `DV`, `HDV`, `S-Video` or `Composite` |
| `MARVINCAPTURE_CAPTURE_DATE` | when the file was begun, local time with the zone: not when the tape was recorded |
| `MARVINCAPTURE_VERSION` | the program's version |

A value is cut to 127 bytes. `ffprobe -show_entries format_tags FILE` lists them.

## Running a capture

```
MarvinCaptureCLI --rew --wait --play --capture out.dv --wait --rew --wait
MarvinCaptureCLI --capture out.dv --wait wallclock=00:05:00 --stop      # 5 minutes of whatever the camera sends
```

The first rewinds the tape, plays it, captures until the deck goes idle or the
signal stays away, and rewinds again. The second captures for five minutes
without driving the deck (point the camera at live view or start it by hand).
The full language (settings, formats, `--split`, timecode waits, `--capture -`
to stream to stdout, exit codes) is in [cli.md](cli.md).

A capture that ends, however it ends (a wait, `--stop`, Ctrl+C), takes the same
shutdown path: the frames already received are written, and a frame the stop landed
in the middle of is dropped (`marvin_dvunits_finish`), so the file always ends on a whole
frame.

The format is detected from the stream. A DV camera gives a raw DV elementary
stream (`.dv`); an **HDV camera gives an MPEG-2 transport stream (`.ts`)**, so
name the output accordingly ([hdv.md](reference/hdv.md)). NTSC and PAL are both handled.
Audio comes through as two `pcm_s16le` 32 kHz stereo tracks.

```
ffplay out.dv
ffmpeg -i out.dv -c:v copy -c:a copy out.avi     # rewrap, no re-encode
```

**Scene splitting (`--split`, DV/HDV).** A confirmed timecode / recording-date
break (HDV: or a jump of the camera's clock) starts a new file (`name-0001`, `name-0002`, ...). A new file is only
created once the new segment is a real one, i.e. it has reached **at least
1 s and at least 1 MB**; the frames are held in memory until then. If the
capture or the tape ends first, or another break arrives first, the
held frames are appended to the previous file instead, so a few odd frames
with a weird timecode at the end of a scene or tape don't leave a tiny file
behind (the very first file is always created). Only content-triggered splits
are deferred this way; a hard size limit would not be. Details:
`src/engine/marvin_split.h`. HDV: the timecode, recording date and rec start mark the camera recorded, and its clock; a break counts
after three GOPs, and the new file starts with PAT, PMT and the picture that opens the GOP where
the new recording begins ([hdv.md](reference/hdv.md#scene-split---split)). HDV to MOV / MKV always
splits, `--split` or not: those files are written live with damaged GOPs repaired and
timestamps from 0 ([hdv.md](reference/hdv.md#mov-and-mkv-written-live-damaged-gops-repaired)). The repaired transport stream
(`--format hdv-ts-repair`) keeps the tape's timing and splits only if asked to.

**An NTSC tape in a PAL camera, or the reverse.** Some cameras play a tape of the other system instead of
refusing it, and send scrambled picture and sound with parts missing. The program says so in a message
that can be closed (CLI: a `warning:` line), and captures all the same. Play the tape in a camera of its
own system. What arrives: [deck-control.md](reference/deck-control.md#a-tape-of-the-other-system-pal--ntsc).

**Tapes that mix formats.** The capture follows the stream: DV <-> HDV, PAL <-> NTSC,
DV's 4:3 / 16:9 and audio mode (sample rate, channels, 12 / 16 bit), HDV's size, frame
rate and interlaced / progressive. A change counts only once it persists, as a scene
break does: **5 DV frames or 3 HDV GOPs** in a row with the new value, so a damaged
frame or GOP never causes one; frames that do not carry the value (no VAUX / AAUX pack,
a picture without a sequence header) neither count nor break the run. The frames are
held in memory meanwhile, so the change is back-dated to its first frame. Then:

| output | new file on |
|---|---|
| raw `.dv` | PAL <-> NTSC (aspect and audio are carried per frame) |
| DV AVI / MOV / H.264 / HEVC | PAL <-> NTSC, aspect (unless the DV aspect is forced: `--aspect`, the GUI's DV aspect), audio mode: they fix them when the file is created |
| HDV `.m2t` / `.ts` | size, frame rate, interlaced / progressive |
| any | DV <-> HDV: the new file has the other kind's format and extension (`--format` per kind), an HDV one starts with PAT, PMT and a GOP |

The new file gets the new format's parameters, and its own kind's options: the format
(`--format` per kind, the GUI's DV and HDV tabs), the aspect (`marvin_capture_opts_t`'s
`aspect` for DV, `aspect_hdv` for HDV: the GUI's DV and HDV tabs; `--aspect` sets both)
and the title, which goes into every file whose format stores one, so a DV AVI after an
HDV `.m2t` has it whichever kind the capture started on. Scene split, the no-signal stop,
the time limit and the retry stay those of the kind the capture started with.
Without `--split` the first file keeps its
name and the ones after a change are numbered: `name.dv`, `name-0002.m2t`,
`name-0003.dv`; with `--split` a change takes the next
scene number. A format change is a hard cut: it never waits for the 1 s / 1 MB minimum,
and a scene break still pending before it is merged into the previous file as usual.
The name check before a capture covers both kinds' extensions. The status shows the
confirmed format, and `MARVIN_EVT_INPUT_FORMAT` is sent when it changes. Nothing is lost
at a PAL / NTSC or DV parameter change (the frame assembler sizes every frame by its own
header, [host-1394.md](reference/host-1394.md)); at DV <-> HDV the last DV frame is kept if it is
complete and the HDV picture in progress is dropped ([hdv.md](reference/hdv.md#tapes-that-mix-dv-and-hdv-or-hdv-formats)).

Standard output (`--capture -`) cannot start a new file: a standard, aspect, audio or
HDV format change goes on in the same stream (raw DIF and TS carry it), but DV <-> HDV
ends the capture: "Capture stopped with 12s captured, because the input changed from
DV to HDV; a pipe carries one format only." (an error: dialog, exit 4).

Tested with synthetic streams only (`test_replay_mixed_dv`, `test_replay_mixed_kind`):
what a camera or deck sends at such a change on a real tape (a bus reset, a gap) is not
known yet.

**Timing.** Before the first byte arrives the core loads our FX2 firmware (if it
does not run already; in that case the FPGA's power is cycled once), loads the `dv` image, starts the
1394 link, finds the camera and connects to its output plug ([startup.md](reference/startup.md)).
`-t` counts from after that. A capture window shorter
than that looks empty. `--debug` shows each step with its time.

**The camera has to be transmitting.** In tape mode with the tape stopped, the
device produces zero bytes, which looks identical to a hardware fault. See
the next section.

## Telling device faults apart from "nothing is being sent"

No data has several causes. Two checks separate them.

**The firmware or the FPGA image did not come up.** The open fails with a message
that says which step failed, for example "loading our FX2 firmware failed: ...",
"the FPGA image dv (dv.rbf) was not found next to the program (firmware/) or in the
image folder set", or a failed load or identity read of the image (`MARVIN_ERR_USB`,
exit 2). A unit that does not recover from that needs a physical replug (a warm reboot
or rebinding the host controller does not cut VBUS).

**The receiver is fine, the source is quiet.** Run with `--debug`: the bring-up
lines show the image (`bringup: loading dv (..., IFCLK 30 MHz, PRST# released)`), the
1394 link (`dvlink: link up, node 0 of 2`), the camera found
(`dvlink: source node 1, Canon HV20; channel 63 (connected on its oPCR[0])`), and the
once-a-second AV/C poll shows the camera answering (`<- STABLE ...` with the transport
state). If all of that is there and still no data arrives, the receive side works and
the camera is not transmitting (tape stopped, nothing playing).

## Proving no data was dropped

Measured with the earlier version of the app (on Pinnacle's FPGA design, before our `dv` image;
with ours, DV and HDV sent from a second box arrive byte-identical, PAL, NTSC and HDV): a 5-minute DV capture (`-t 300`) checked three independent ways: 8,967 frames
(99.73% of the 8,991 NTSC expects; the shortfall is start-up latency), 89,670
DIF sequences with none zero-filled, **0 CIP/DBC discontinuities** over
2,242,030 data blocks, and `ffmpeg -f null -` decoding it with **0 errors**.
A 5-minute HDV capture was likewise clean (7,487 pictures, 0 TS continuity
errors).

**The camera gives us no timecode in live view.** The SMPTE timecode pack is
absent, and REC DATE/TIME read "no information". That is normal (timecode comes
off tape), so timecode cannot verify continuity here, and ffmpeg prints
`Detected timecode is invalid` once. Don't re-litigate it.

What is used instead:

**CIP/DBC continuity**, tracked from the `dv` image's records (`marvin_dvunits.h`: a DBC
break is reported as data lost in transit; the replay tests check it). The shipped
programs report its effect on frames rather than as a continuity line: a DV
frame that lost some of its blocks comes out with them zero-filled and counts in
`frames_error`, an HDV picture that data was lost from counts in `frames_error`
too (the continuity counters miss a loss of 16 packets of a PID, the DBC does
not); a frame that never arrived at all (a stall of the host or the
bus: whole frames missing from the stream) counts in `frames_dropped`, its
number worked out from the DBC jump and the DIF sequence numbers (a loss of
more than about 25 frames wraps the 8-bit DBC and is counted as one frame at
most). The block count itself (`lost_blocks`) is only a diagnostic and is not
shown:

The IEC 61883 CIP header carries a data block counter that the *camera*
increments once per 480-byte data block, modulo 256. A jump means data was lost
somewhere between the camera's transmitter and the file. Empty rate-padding
packets are skipped (implementations disagree over whether their DBC is the
previous or the next value); the image gives them no record at all. The start of
the stream is not loss: the camera is already sending when the receive starts, so the
first frame is usually partial, and it is dropped without being counted.

For HDV the DBC is weak (a hole of exactly 32 source packets wraps it), so the
per-PID TS continuity counters are authoritative there; see [hdv.md](reference/hdv.md).

**An independent decode.** `ffmpeg -v error -i out.dv -f null -` should print
nothing (apart from the timecode line above); `-map 0:v:0` for `.ts`. Compare
the frame count with the wall-clock duration.

For analog, the capture's counters say why a frame is not a fresh, whole one (see "The frame
counter" below); a clean run shows zeros ([analog.md](reference/analog.md)).

### Frames with error (live counters)

The status snapshot (`marvin_get_status`, see `marvin_api.h`) carries error counters
next to the frame counts, as a total (since the capture started, or since the
session started while not capturing) and for the current clip (restarts with
every output file): `frames`/`frames_error`/`frames_dropped` and
`clip_frames`/`clip_frames_error`/`clip_frames_dropped`. A frame counts as "with
error" when:

- **DV**: a DIF block is missing or its ID does not match its position (a lost
  sequence is zero-padded, so it shows up here), a video block has a non-zero
  STA status nibble (7/15 = error, 2/4/6/10/12/14 = concealed by the camera),
  every sample of an audio block holds the DV error code (0x8000 in 16-bit,
  0x800 in 12-bit audio), or ~every video block
  is STA 14 (a Samsung camera that re-encoded the frame). A frame with >= 90 %
  of its blocks missing is also "dropped".
- **HDV**: transport_error_indicator, a continuity-counter gap on any PID (not one on a
  packet that sets discontinuity_indicator), a
  video PES that does not start properly or has no picture header. A B or P
  picture that depends on a damaged I/P picture of the same GOP counts as damaged
  too (a damaged I/P damages the P pictures after it up to the next I, and the
  B pictures that use it). An audio-only gap marks that picture but does not
  spread. A stream break (rewind, pause) restarts the tracking instead of
  counting as loss.
- **DV and HDV, muted sound**: digital silence (every sample of every channel 0) for 20 ms to 5 s with sound
  before and after it. Some cameras and decks write that where they could not read the sound; the data itself is
  intact. Not counted: the moment of silence with which a camera starts a recording (0.68 s on Sony DV: the
  recording date and time jump there), longer silence, and silence at the start or end of the capture. Its frames are added
  when the sound is back. The log says where it was. What was found on real tapes: [hdv.md](reference/hdv.md#muted-sound).
- **Analog**: up to half of its lines missed (those lines come from the frame before).
  A frame repeated whole is counted as dropped only (by cause, below): the file gets a whole
  picture in its place.

Verified against the repo's fixtures only (clean camera frames report zero
errors, injected damage is detected); the live-camera behaviour of the quirk
heuristics is untested here. The clip counters count a unit when it arrives, so
frames held back by a pending scene cut (the split lookahead and, until the cut is
confirmed, the hold-back FIFO: about a second) land in the previous clip.

### The frame counter (status bar and tooltip)

The status bar shows the counts short, numbers first (`marvin_format_frames`): DV / HDV
`61.8k · 45 err · 0 missed`, analog `61.8k · 18 missed`
(missed: frames lost, the one before shown again in their place, or refused by a too slow disk). Its tooltip (`marvin_format_frames_detail`) says whose totals they are
("Since capture start (41m12s)", "Since the input was selected (3m05s)", or "Last capture (ended
14:32, 41m12s long, 3 files)": when a capture ends its totals stay as they were, nothing more is
counted, until the next capture or input switch). While no video comes in and no capture runs, a click on
the counter (Windows, macOS) resets it ("Since the counters were reset (12s)"). The deck's name beside it works the same way: with
rewind and retry on, its tooltip lists what the retry measured of the deck ("Deck performance parameters for error retry:"), saved per
deck in `cameras.ini`, and a click resets that ([retry.md](retry.md#the-deck-model)). A verdict follows the counter:

| Verdict | Frames with errors (analog: without sync, or incomplete) | Frames missed or not written |
|---|---|---|
| no problems | none | none |
| good | up to 0.1 % | up to 0.01 % |
| some problems | up to 0.25 % | up to 0.025 % |
| many problems | more | more |

The worse of the two counts. Pictures a dropout of the tape cost are errors, not missed ones, also where a retry could not read them. The shares are of at least 7,500 frames (5 minutes), so one bad frame at the start
of a capture is not "many problems". Example:

```
Since capture start (10m16s): some problems
11 of 10.8k frames have errors (0.1 %), none in the last 5 min

Tape and deck
  Picture errors: 11 frames · Sound errors: 1 frame
  Unreadable picture data: head A 0.02 %, head B 0.02 %

Computer and USB (Pinnacle 510-USB)
  Nothing missed
  Device buffer 7 % peak, 7 % average · 3.7 MB/s (last 5 min)
```

The causes are grouped; one without frames is left out:

- **Tape and deck** (DV / HDV): frames with picture errors and frames with sound errors. The line above has the
  frames with either, in percent, and those in the last 5 minutes of frames (7,500 PAL, 8,991
  NTSC; once more than that were counted; not for HDV MOV / MKV or DV to H.264 / HEVC, whose files count their own).
  For DV also the picture data **each drum head** could not read, in % of the blocks that head
  read (the sound's instead when only that differs between the heads): each DIF sequence is one track on the tape and the two heads read the tracks in turn, head A
  the even ones, head B the odd ones (which is which the data does not say; the same split as dvmerge).
  Bad: a video block with an STA error or concealment, an audio block with the error code; blocks
  lost on the way to the computer are not counted. More than 1 percentage point between the heads gets a
  warning: a worn, dirty or damaged head in the recording device or the playback machine.
- **Signal** and **Incomplete frames** (analog; each frame has one cause): without vertical sync lock (kept as they came, or
  frozen, the previous frame repeated: as "While the sync is lost" says, and also with "pass through when possible"
  where no frame came for a frame period or more with no data lost meanwhile (the signal jumped or
  stopped), or more than half of it was missed); incomplete: more than half of
  the lines missed (frozen), or up to half (those lines from the previous
  frame). Lines are missed when the computer did not read from USB in time (assumed the usual cause), or when the
  decoder loses its place in a tape's signal and cuts a field short. Every other frame is in the file, once; the file
  is constant 25 / 29.97 fps, and after a jump the audio is fitted to the picture (at most 1 %
  faster or slower until they match again; without a jump it is copied as it is). Signal also has the source's
  speed against nominal (average of the last 5 minutes).
- **Computer and USB** (with the unit's name): frames missed (the computer did not read from USB in time; analog: the
  previous frame repeated), frames the disk refused, and for analog the sound lost in transfer (its gaps are bridged or faded,
  [analog-engine.md](reference/analog-engine.md)).
- **This file** (DV / HDV, while capturing): the open file's frames with errors and missed, once it is not the whole
  capture (after a scene cut).

Missed frames above 0.01 % add a hint to check that the unit does not share its USB bandwidth.

After a capture has ended, the message over the empty preview shows the same text below its sentence
(`marvin_preview_capture_info`) until video comes in again.

The Computer and USB group ends with the unit's own numbers over the last 5 minutes of frames, e.g. `Device buffer 62 % peak,
18 % average · 3.7 MB/s (last 5 min)`: how full its **device buffer** got and its **USB bandwidth** (all it sends).
The buffer is, for analog, the FPGA's record FIFO; for DV / HDV the FPGA's stream
FIFO and the FireWire chip's receive FIFO together. A peak near 100 % means the computer read late
enough that the unit nearly (or at 100 %: really) had to drop data. Only with the images that report
it (dv HDL revision 8, acap / araw 7); [device-buffers.md](reference/device-buffers.md).

A frame with both kinds of error is in both lines, and once in the status bar's "err". What is not sound counts
as video, so every "err" frame is in at least one line:

| | audio error | video error |
|---|---|---|
| DV | an audio block missing or with the error code, muted sound | any other: STA status, a missing video, VAUX, subcode or header block |
| HDV `.m2t` | gap, transport error or bad sync byte on the audio PID, muted sound | any other: the picture's own damage or its reference's, data lost in transit (which PID is unknown; if audio went too, its counter shows it), damage on PAT / PMT / AUX |
| HDV MOV / MKV, repaired `.m2t` | audio replaced by silence, muted sound | re-encoded picture |

The fields are in `marvin_status_snapshot_t` (`frames_error_video` / `_audio`, "Frame counters by cause", `head_blocks` / `head_bad`, `device_buffer_peak` / `_avg`, `usb_bytes_per_s`).

### Sizes and time left (live)

The same status snapshot reports `clip_bytes_written` (the current file),
`total_bytes_written` (every file of this capture), `disk_free_bytes` and
`est_seconds_left` (free space / data rate; divide by 3600 for hours). The rate
is, in order: the **measured** rate of the running capture (average of the last
10 minutes, from 60 s of data on; the reported time left is held steady, so it counts
down minute by minute and a wobble of the rate does not make it jump back), for analog FFV1 the rate **learned** from the
previous capture, else the **nominal** one: DV and HDV 13 GB/h (about 25 Mbit/s),
analog AVI from what the core writes (YUY2 720x576 at 25 fps or 720x480 at
29.97 fps plus 48 kHz 16-bit stereo, about 21 MB/s), FFV1 30 GB/h (x 0.95 for the
"smallest" compression level FFV1 is always written at), H.264 / HEVC from the quality setting
([below](#h264--hevc-the-systems-video-encoder)).
`est_rate_source` says which (0 / 1 / 2) and `est_bytes_per_hour` is the rate.
An FFV1 capture saves its 10-minute average every minute and when it ends as
`ffv1_bytes_per_hour` in the `[core]` section of the settings file
(`core.ffv1_bytes_per_hour` for `marvin_settings_get/set`), as the "fast" level's
rate; implausible values (< 1 GB/h, > 300 GB/h) are ignored.

### When a capture stops by itself

Every end of a capture is reported once, after its files are closed, as
`MARVIN_EVT_CAPTURE_ENDED` (`a` = `marvin_stop_reason_t`, text = one sentence such as
"Capture stopped with 12m30s captured, because the output drive is almost
full (60 MB left)." or, for a normal end, "Capture finished: 12m30s captured. The end of the tape was reached.") and in the status (`stop_reason`, `stop_captured_s`,
`stop_text`, kept until the next capture starts). The captured time is the
frame count, not the wall time (a retry's re-reads are not counted twice).

`marvin_stop_reason_abnormal()` splits the reasons. **Abnormal** (device or camera
gone, disk full, write error, any error): the GUI shows the sentence in a
dialog (with a button to the saved file), and `MarvinCaptureCLI` exits with 4. **Normal** (the
user's stop, the no-signal timeout, the time limit, end of tape): no dialog;
the GUI shows the sentence in the status bar instead of "Ready" until the next
capture starts (not for the user's own stop), followed by the saved file: "Saved tape-0001.avi"
(`marvin_format_saved_file()`, status field `saved_file`), which is all it shows after the user's own stop.
"Show in folder" / "Show in Finder" (Android: the library) is in the message over the empty preview, on the
notification, and a click on the status text away; a click on the storage item opens the output folder. Advice
about the tape or the cable is only given when the capture got no video.

| reason | when |
|---|---|
| `NO_SIGNAL` / `TIME_LIMIT` | the no-signal timeout or the time limit |
| `END_OF_TAPE` | replay device: the end of the file |
| `DEVICE_LOST` | the USB stream failed and the unit no longer answers a standard GET_STATUS on EP0 (unplugged); the session goes to ERROR. Another USB failure is `ERROR` |
| `CAMERA_LOST` | DV / HDV: the FireWire bus was reset while the capture was under way (cable moved, camera switched off): frames were lost, so it stops rather than carry on in the same file |
| `DISK_FULL` | free space on the output drive fell below what finishing the file needs: 64 MB, plus what the disk writer still has queued. Checked once a second. Also an analog file on a FAT32 drive that reached its 4 GiB limit (see "Long captures") |
| `WRITE_ERROR` | writing a file failed, or the next file (split, pass, format change) could not be created. The file keeps what reached the drive: a raw `.dv` / `.m2t` ends with a cut frame or picture, an AVI or MOV was not finished (its index or `moov` could not be written). An AVI can still be read by scanning it (ffmpeg does; many players and editors cannot), a MOV without its `moov` cannot be opened at all. MKV, raw `.dv` and `.m2t` stay readable. A drive that is full gives `DISK_FULL` instead, before writing fails |
| `ERROR` | any other error: a USB failure, a failed video encoder, HDV to MOV / MKV whose checking (decoding every GOP) or repair of damaged GOPs cannot keep up with the capture ([hdv.md](reference/hdv.md#mov-and-mkv-written-live-damaged-gops-repaired)), and standard output seeing the tape change between DV and HDV |
| `DISK_SLOW` | the output drive could not keep up and the disk writer's queue filled (64 MB for DV / HDV, ~18 s; 512 MB for analog, ~25 s). The file ends cleanly before the first unit that did not fit, rather than going on with a hole: the sinks count frames, so a lost analog frame would shift the audio against the video for the rest of the file |
| `DECODE_SLOW` | analog: this computer could not keep up with the stream: in practice the software decoder (`--decoder software`, araw) running slower than real time. The USB data waits in a host buffer sized for a 3 s stall at the stream's highest rate (87 MB for the software decoder: 3 s of uncoded S-Video, ~6 s of composite; 65 MB for the hardware decoder); a stall the buffer absorbs is caught up afterwards, nothing lost. The capture stops (the file closed and complete up to there, no repeated frames) when the buffer is 80 % full and not emptying, 95 % full, the decoding fell further behind for 20 s in a row (decoder at 0.975x real time or slower), or USB data was thrown away (a stall longer than the buffer). The text says which and suggests the hardware decoder (Decoder: Hardware, `--decoder hardware`) or closing other programs. While it is behind, the CLI's status line shows `behind N s (buffer P %)` |

A capture that drives the deck (`start_deck`) stops the tape when it ends for
any reason except a lost device or camera.

**No video.** A capture that ends without a single video frame having been
written (an empty tape: the wait conditions are met or the capture is stopped
while nothing ever arrived) leaves no file behind: no output file, no
`--keep-raw` file, no temporary file, and an existing file that `--overwrite`
would have replaced is not touched. The sinks create a file only when its first
video unit is written (`marvin_sink_lazy`, `src/sinks/sink_lazy.c`; audio that
arrives before the first video is dropped), and a scene file that gets no unit is
never created. The core reports it as `stop_no_video` in the status (1 until the
next capture starts) and, when the end was not abnormal, as
`MARVIN_EVT_NO_VIDEO` right after `MARVIN_EVT_CAPTURE_ENDED`; `stop_text` and the
`CAPTURE_ENDED` text are then "No video received; nothing was captured to PATH."
(to standard output for `-`), plus " The capture stopped because ..." when it
was not the user's stop. The GUI shows it as a warning bar and in the status bar;
`MarvinCaptureCLI` prints the sentence and, once the script has run to its end,
exits 5 (a more severe error code wins; see [cli.md](cli.md)). An abnormal end
without video (device lost, disk full) keeps its dialog / exit 4 and only sets
`stop_no_video`. A capture whose output file or directory cannot be created is
now noticed when the capture starts only for a missing directory; any other
failure shows at the first frame, as a write error.

### The USB thread must never wait on the disk

Found while chasing sporadic single holes in HDV captures; it applies equally to DV and analog. The holes always sat ~5 s into a run (the first time the kernel's
writeback flusher fires), each following a 40-50 ms stall in the capture callback
(`fwrite` blocked on the filesystem): the device's receive FIFO overran while the host was
not reading and dropped whole bus cycles.

So the USB side never touches the disk. With the `dv` image a reader thread keeps 256 reads
of 512 bytes queued on each of EP 0x82 and EP 0x86 and puts the isochronous records into an
8 MB ring (about 2 s of DV, `marvin_dvlink.h`); the session turns them into frames and hands
them to a 64 MB ring drained by a second thread that writes the file (`marvin_writer`). If
that queue ever overflows, the capture stops (`DISK_SLOW`, above).

Closing a file is the other long wait on the disk: it drains the writer queue
and finalises the container (HDV to MOV / MKV also waits for the GOP repairs still
running). A file is therefore handed to a closer thread
(`src/engine/marvin_closer.c`) and the capture goes straight on into the next
scene; the files close one at a time, in order, each with its
`MARVIN_EVT_FILE_CLOSED` (now also for a scene split). The end of a capture
(`MARVIN_EVT_CAPTURE_ENDED`, `capture_end_seq`) is still reported only once every
file is closed; until then the session is in `MARVIN_STATE_STOPPING` with the
session lock released, so status calls answer at once and the GUIs show
"Finishing NAME…" (the Stop buttons read "Finishing the file…", disabled).
Commands posted meanwhile stay pending and run after it. The free-space check adds what the files still
being closed have queued.

## Long captures

Captures up to 8 hours must work. The limits below only bite after that and
are accepted as they are:

| limit | where | reached after |
|---|---|---|
| Analog AVI: 1024 OpenDML segments of 1000 MiB (~1 TB) | `SUPER_ENTRIES` in `src/core/avi_writer.c` | ~14.2 h (PAL/NTSC at ~21 MB/s); then the write fails (`WRITE_ERROR`), the file whole and indexed up to there |
| AVI audio `strh dwLength` is 32-bit samples | `avi_close` | 24.8 h at 48 kHz: players show the wrong audio length; the data is intact |
| Windows GUI analog elapsed time is formatted `hh:mm:ss` | `MainViewModel.StatusTimeText` | 24 h: the display wraps to 00:00:00 |
| Windows GUI "Stop after" / "Stop no signal" | `Maximum="600"` | 10 h |
| `MarvinCaptureCLI` durations (`HH:MM:SS`, `80s`, `1h2m3s`, seconds) | `marvin_dur_parse` | 99:59:59 |
| `MarvinCaptureCLI` waits at most 30 min for a file to close | `close_capture` in `src/engine/marvin_script_run.c` | not in practice: closing drains the writer queue (at most 64 MB for DV / HDV) |
| MPEG-TS PTS/PCR are 33-bit at 90 kHz | the HDV MOV / MKV sink, the scene split, FFmpeg (preview) | 26.5 h; all of them handle the wrap |

Not a time limit, but the same in practice: a FAT32 drive takes no file over
4 GiB. A DV or HDV capture to a file on one goes on in a new file before the
limit, about every 19 minutes for DV: `NAME.EXT`, `NAME-0002.EXT`, ... (with
`--split`, the next scene number), cut on a frame (DV) or a GOP with the PAT
and PMT in front (HDV), each file 64 MiB short of the limit, which leaves room
for an AVI's index or a MOV's `moov`. HDV MOV and MKV files are cut 304 MiB
short of it (about 3.7 GiB): their sink holds up to 224 MiB of its own that only
reaches the file later (64 MiB of GOPs waiting to be checked, 160 MiB waiting
behind a repair; `MARVIN_HDVMUX_QUEUE_MAX` in `src/sinks/marvin_sink.h`), plus 16 MiB
for the index written at close (`marvin_stop_file_cap_queued()`). An analog capture stops there instead
(`DISK_FULL`, "the file reached the 4 GB size limit of the FAT32 drive"; about
3.5 min of AVI, 8 min of FFV1), with the file finished. Standard output is not
affected. The output check says which happens before the capture starts. Use
exFAT or NTFS for long analog captures.

**Counters.** The device's video and audio packet counters are 16-bit and wrap
every 65536 frames (43.7 min PAL, 36.4 min NTSC). Compare them only with the
previous value, never with the value at the start: the half-range test
`(uint16_t)(seq - first) >= 0x8000` turns true 32768 frames in (21m50s PAL)
and, until it was fixed, dropped all analog audio for the next 21m50s. `long`
is 32-bit on Windows, so it must not hold bytes, samples or device ticks.

## H.264 / HEVC (the system's video encoder)

Analog and DV can also be written as H.264 or HEVC with FLAC audio in Matroska
(`MARVIN_FMT_ANALOG_H264_MKV`, `_HEVC_MKV`, `MARVIN_FMT_DV_H264_MKV`, `_HEVC_MKV`; on the command
line `--format h264-mkv`, `hevc-mkv`, `dv-h264-mkv`, `dv-hevc-mkv`). They are lossy: small
files (about 4 GB per hour for H.264 and 3 GB for HEVC at the default settings, against
30 GB for FFV1 and 13 GB for DV), not an archive copy. HDV is not offered (its transport
stream is compact already). The file is written live, like FFV1: a crash leaves a playable
file and nothing is remuxed at the end.

The encoder is the operating system's own, through FFmpeg's wrappers
(`src/sinks/marvin_hwenc.c`), so the build stays LGPL:

| Platform | Encoder | Quality setting becomes |
|---|---|---|
| Android | `h264_mediacodec` / `hevc_mediacodec` (NDK MediaCodec, no JVM) | VBR at the bit rate below (constant quality is rare on phones and the NDK cannot ask for it) |
| macOS | `h264_videotoolbox` / `hevc_videotoolbox`, hardware only | Apple Silicon: constant quality, VideoToolbox quality = 100 - 1.9 x value (18 -> 66); Intel: the bit rate below |
| Windows | `h264_mf` / `hevc_mf`: the GPU's encoder (`hw_encoding=1`), else Microsoft's software one | constant QP = the value (`rate_control=quality`, `CODECAPI_AVEncVideoEncodeQP`); the bit rate below is set too for an encoder that ignores it |
| Linux | none: the formats are not offered | |

The quality setting (`marvin_capture_opts_t.video_quality`, `--quality`) is on x264's CRF scale:
0 (best, biggest) to 51, default 18, 6 steps double or halve the size. Where an encoder has
no constant-quality mode the bit rate is

    bits per pixel = 0.30 x 2^((23 - quality) / 6)   (x 0.65 for HEVC)
    bit rate       = bits per pixel x width x height x frames per second (x 0.75 when deinterlaced)

clamped to 0.25 - 20 Mbit/s (12 Mbit/s on Android, the limit of its software AVC encoder):
5.5 Mbit/s for PAL H.264 at 18, 3.1 at 23. The same formula gives the size estimate before a
capture has measured its own rate (`marvin_estimate.h`, `marvin_format_quality_hint()`).

Interlacing (`deinterlace`, `--deinterlace`): none of the encoders can code fields, so either

- **deinterlace** (default): FFmpeg's `bwdif` turns every field into a frame, 25i into 50p,
  29.97i into 59.94p, with the source's field order (analog top field first, DV bottom
  field first); about 1.5 times the size, plays smoothly everywhere; or
- **keep fields**: each interlaced frame is encoded as one progressive picture and flagged
  progressive. Chroma is subsampled per field (`hwenc_convert.c`), but the encoder still
  compresses both fields as one picture, which costs quality on motion, and players show
  combing unless they deinterlace.

Every encoder gets: a keyframe each second, no B-frames, H.264 High / HEVC Main, BT.601
limited range, the SAR of the other formats. DV is decoded with FFmpeg's `dvvideo`; its
audio (32, 44.1 or 48 kHz, one or two stereo pairs) goes through the same per-frame demux
and silence padding as DV to AVI / MOV. Scene split and the retry of bad sections work as for
the other DV formats.

**Availability.** `marvin_formats()` lists these formats only where the encoder opens:
`marvin_encoders_probe()` opens each one once (720 x 576, 25 fps) on a thread of its own and
caches the result for the process, typically 50-300 ms per encoder, up to about a second on
a phone that needs every fallback (NV12 or YUV420P input, with or without the profile);
GUIs call it from a worker thread at start-up. A capture with a format whose encoder is
missing is refused (`MARVIN_ERR_CODEC`, the reason in `marvin_check_output()`'s message; exit 1
on the command line). An encoder that fails or hangs (no picture taken for 10 s) during a
capture ends it with an error.

**Settings for GUIs.** `marvin_format_options()` says which of `deinterlace` and `video_quality`
apply to a format (`has_ffv1_compression` is always 0: FFV1 is always written at "smallest"), with ranges, defaults, labels and help texts;
`marvin_format_quality_hint()` is the size line under the quality control.

**Testing without an encoder.** `MARVIN_HWENC_ENCODER=ffv1` (tests only) makes FFV1 stand in for
both encoders, so the whole path runs on Linux (`tests/sinks/test_hwenc_sink.c`,
`tests/engine_replay/test_replay_hwenc.c`); the file then holds FFV1.

## Diagnostics

`MarvinCaptureCLI --debug` (and `MarvinCaptureGUI --debug` on Windows, or the
binary inside the app bundle with `--debug` on macOS, which mirror the log on the
console they were started from) is the one switch: it prints the core's
debug log, see [cli.md](cli.md#log-file-and-stopping).

### The GUI's log file

The GUIs always write the log (info and up; debug lines too with `--debug`) into a file
`MarvinCapture-YYYYMMDD-HHMMSS-<pid>.log` in the system's temporary directory: on Windows
`%TEMP%`, on macOS the per-user temporary directory (`echo $TMPDIR`), on Android the app's
cache directory. At each start the program deletes
its own log files there that are more than 7 days old (Windows itself does not clean up reliably). The core writes the lines from the
thread that logs them, so the file is complete even while the window hangs. The path is
the first line of the console output. On Windows "..." > "Open current log file" / "Open log
folder" open it (Notepad++ if installed, else Notepad; Explorer); on macOS the same two items
are in the Help menu.

What the session and the deck do is logged in words (`marvin_format_event()`): `Deck: Rewinding`,
`Session: capturing`, `File opened: ...`, `Capture ended: ...`.

Every dropped frame of a capture gets a warning line: how many, what happened, where (the
tape's timecode), the file, and what is likely wrong. For example:

```
warning: session: 2 frame(s) dropped, lost in transit (DV, 300 DIF block(s) missing) after 00:12:34:05 in tape-0081.avi. The frame before it was clean: more likely data lost on the FireWire cable or the USB bus (...) than the tape. ... Retry re-reads it, unless ...
```

The causes: **lost in transit** (whole DV / HDV frames that never arrived; a clean frame before
the hole points at the FireWire / USB link, one with tape errors at the tape), **arrived nearly
empty** (a DV frame with >= 90 % of its blocks missing), **arrived cut apart** (a DV unit of
neither 10 nor 12 DIF sequences), **lost waiting for an HDV sequence header** (after a format
change), and for analog **repeated because the frame came short** (the USB bus did not keep up)
and **repeated by the device** (an unstable source). A frame lost in transit that a retry
re-reads gets an info line ("retry re-read a DV frame lost in transit ...") and is no longer
counted. After 200 such lines a capture logs no more of them; at its end one line sums up all
of them, the frames the full disk queue refused included:
`session: capture summary: 3 dropped: 4 lost in transit (1 re-read by retry, now in the file)`.

To follow the counters, the log also has:

- `session: N frame(s) with errors written at <timecode> to <timecode>: N video, N audio, N missing
  DIF block(s), N in the worst frame` for each run of frames that went into the file with errors
  (with retry: after their last re-read; up to 12 good frames in a row do not end a run; at most
  200 lines per capture);
- `session: counters: N frame(s) in the file, N with errors (+N), N dropped (+N) since the last
  line; retry <what it does>` when the error or drop count changed (at most every 5 s);
- every retry step: `session: retry: section 3: ...`, its winds, landings and attempts (see
  [retry.md](retry.md#the-log-how-well-it-works));
- `session: the deck is not playing forward ...` when the deck rewinds or stops by itself (at the
  end of the tape) and what it sends is kept out of the capture, and frames lost in transit that
  are not counted (during a retry's wind or re-read, before a capture's first frame).

For a window that stops responding ("not responding") the log says why:

- `diag: the UI thread has not been back for 3.0 s; its call into the core now: ...` while
  the window's thread is stuck (with the call into the core it is in, if any), and
  `diag: the UI thread is back after 7.4 s` when it recovers;
- `diag: marvin_... took 812 ms` for a call from the window that took 0.25 s or more, and
  `diag: marvin_... has been running for 2.0 s` while one takes longer than 2 s;
- `diag: ... waited ... ms for the session lock (held by ...)` and `diag: ... held the
  session lock for ... ms` for waits on, and long holds of, the session's lock.

One environment variable, for testing:

| variable | effect |
|---|---|
| `MARVIN_REPLAY=<file>` | the virtual replay device, see below (used by the ctest suite) |

## A trap

**A non-transmitting camera is indistinguishable from a dead device** unless
you check the two things above. One investigation concluded the device had been
bricked by the stop sequence when it had not.

## Testing without hardware

Set `MARVIN_REPLAY=<file>` or pass `-d <file>` (a `.dv`, an MPEG-2 TS such as a `.ts` / `.m2t`
HDV capture, or a dv image USB dump: magic `MCDVUSB1`, `src/engine/marvin_dvsynth.h`, such as the
`dvusb-*.bin` files the ctest suite makes in `build/<os>-<arch>/core/tests/data/`) to get a
virtual "replay" device that plays a recording back through the full pipeline.

```
MarvinCaptureCLI -d build\windows-x86_64\core\tests\data\dvusb-pal.bin --capture out.dv --wait idle
```

The ctest suite is built on this; see [building.md](building.md) and
[../tests/data/README.md](../tests/data/README.md).
