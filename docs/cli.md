<!-- Generated from docs/cli.md.template by scripts/sync-cli-help.sh (run by the build): edit the template, not this file. -->
## Help text

The text printed by `--help` (followed by the device list). It is defined once,
in `src/engine/marvin_script.c`; the build (`scripts/build.sh`, `scripts/build.ps1`)
fills it in here, so edit the C source, not this block. On a
terminal the CLI wraps it to the window width; piped, it is left unwrapped.

```text
Usage: <program> [settings and actions...]

Arguments are processed left to right. Settings change what the steps after them do; actions each do one thing. An action's argument is the next word unless it starts with --; --wait=idle also works.
Transport actions (--rew --ff --play --pause --stop --eject --play-mode --avc-play --avc-wind) return as soon as the deck has accepted the command, not when it has finished. Use a wait to wait for it to complete (for example --rew --wait).
Refused as probably not meant: a transport action or another --capture right after --capture, or --capture as the last action (each closes the capture before it gets a frame: put a wait after it), and any action after --eject.

Settings cannot change while a capture is open (from --capture until the next transport action, --capture or the end of the arguments).

General:
  -d, --device ID          device id (usb:2-1), serial (as on the label: its last 8 digits, e.g. 61702907), label ("Relabel device" in the app), or a .dv/.ts/.m2t file or a dv image USB dump to replay (default: first device). See the device list at the end of this text. Only before the first action.
                           fd:N: the USB device behind open file descriptor N, for Android, where programs cannot list USB devices (Termux: termux-usb passes the descriptor; see docs/cli.md). Linux and Android only.
  --log FILE               also write everything printed (with --debug: the debug log) into FILE, overwriting it; use this rather than piping into Tee-Object: Ctrl+C on a PowerShell pipeline kills the program before it can finish the file. Only before the first action. Without it there is still a log of every run, with more detail than is printed (the core's info lines), in the same folder as the GUI's (the system's temporary folder: MarvinCaptureCLI-DATE-TIME-PID.log, deleted after 7 days); its path is printed at the start.
  --debug                  status as one plain line per second, plus debug logging (raw AV/C traffic, bring-up details)
  --overwrite              overwrite an existing target file (else an error)
  --exit-when-done         GUI only: close the window when the steps finish, with the exit code below. The CLI always exits when done and ignores this.

Input:
  -i, --input dv|svideo|composite
                           dv = DV and HDV over FireWire (default). svideo / composite = the analog inputs (picture and stereo audio)
  --std S                  analog standard: auto pal ntsc pal-m pal-n pal-60 ntsc-443 ntsc-j secam. auto (default) finds pal, ntsc, ntsc-443 or pal-60 from the signal

Output file:
  --format KEY             output file format. Overrides the file extension if one is given with the file name passed to --capture; the format's extension is appended if none is given. One per input signal type:
                             analog (-i svideo|composite)  avi ffv1-mkv h264-mkv hevc-mkv
                             DV  (-i dv, DV tape)          dv dv-avi dv-mov dv-h264-mkv dv-hevc-mkv
                             HDV (-i dv, HDV tape)         hdv-ts hdv-ts-repair hdv-mov hdv-mkv
                           A later --format for the same signal replaces the earlier one. If no --format suits the signal that arrives, the --capture file extension decides (.avi .mkv for analog; .dv .avi .mov for DV; .ts .m2t .mov .mkv for HDV). If there is no extension either, the default is used: the first format listed above for that signal. An extension the arriving signal cannot use falls back to the default with a warning.
                           h264-mkv, hevc-mkv, dv-h264-mkv and dv-hevc-mkv encode with the operating system's own (normally hardware) video encoder, with FLAC audio: small files, but lossy. Windows, macOS and Android, where the encoder is there; never on Linux. A --capture with one that is missing fails (exit 1). See --quality and --deinterlace.
                           hdv-mov and hdv-mkv are written live, every GOP decoded to check it: undamaged GOPs are copied; damaged ones (tape dropouts: a lost or flagged packet, or anything the decoder had to conceal) are encoded again from the decoded pictures as MPEG-2 of the same size and bit rate; lost pictures repeat the one before and lost audio is silence, so each file keeps the tape's length and its sync, with timestamps from 0. Frames re-encoded or with silenced audio count as errors. Not truly lossless: editors such as DaVinci Resolve take the files better, but can no longer tell where the damage was; for a truly lossless copy use hdv-ts. They always split into scenes, as with --split (each recording gets its own numbered file). If the computer cannot keep up (checking, or repairing a badly damaged tape), the capture stops (exit 4): use hdv-ts then.
                           hdv-ts-repair (.m2t or .ts, only with this key: the extension alone means hdv-ts) checks and repairs in the same way, but stays the tape's own transport stream: only the packets of damaged pictures and damaged sound are replaced, the rest (timestamps, the tape's timecode, the recording date) stays as it came, and a tape without damage gives the same file as hdv-ts.
  --quality N              H.264 / HEVC: 0 (best, biggest files) to 51 (smallest), like x264's CRF: 6 steps up halve the size (default 18)
  --deinterlace yes|no     H.264 / HEVC: yes (default) turns every field into a frame (bwdif), 25i into 50p and 29.97i into 59.94p; no keeps the fields, storing each interlaced frame as one progressive picture, which loses quality on motion
  --pcm-audio yes|no       hdv-mov and hdv-mkv: yes converts the tape's MP2 audio to 16-bit PCM, about 0.5 GB per hour more but more compatible; no copies the MP2 audio. Default: yes for hdv-mov (DaVinci Resolve imports a MOV with MP2 audio without sound), no for hdv-mkv
  --timecode-track yes|no  dv-mov and hdv-mov: yes (default) adds a timecode track that starts at the tape's timecode, so that editors show it; hdv-mkv: stores that timecode as a tag (MKV has no timecode track; many programs ignore the tag). no leaves it out. A recording without timecode gets none either way
  --aspect auto|4:3|16:9   (default auto) sets the display aspect ratio flag in the output file, for the formats that store one: avi, ffv1-mkv, h264-mkv, hevc-mkv, dv-avi, dv-mov, dv-h264-mkv, dv-hevc-mkv, hdv-mov, hdv-mkv, and the analog NUT stream on stdout. Raw .dv (dv) and .ts/.m2t (hdv-ts, hdv-ts-repair) files have no such flag and are unchanged: players take the aspect from the video itself. auto = from the stream for DV, 16:9 for HDV, 4:3 for analog.
  --split                  scene split (DV/HDV): a confirmed timecode or recording-date break (HDV: also a jump of the camera's clock, or its mark for a new recording) starts a new file. Always on for hdv-mov and hdv-mkv. Files are named NAME-0001.EXT, NAME-0002.EXT, ... (NAME is the --capture path without its extension). A new file is only started once the new scene is at least 1 s and 1 MB long; shorter scraps are appended to the previous file.
  --title T                metadata title, stored by avi, ffv1-mkv, h264-mkv, hevc-mkv, dv-avi, dv-mov, dv-h264-mkv, dv-hevc-mkv, hdv-mov, hdv-mkv and the analog NUT stream on stdout, and by raw .ts/.m2t (hdv-ts, hdv-ts-repair, and HDV on stdout) as the DVB service name (ffprobe: the program's service_name; MediaInfo: "Service name"). Raw .dv (dv) files have no title. A tape that switches between DV and HDV gets it in each file whose format stores one.
  --double-speed           Write a DV tape that plays in slow motion at normal speed: each frame once (a deck repeats it 2 to 16 times), its original sound, or every other sample where the deck slows the sound down (such decks may also delay it a little). Intended for use with --play-mode slow (or slow-fwd-1 ...): some decks read certain tapes much better in slow motion. The speed is measured from the frames; captured= and the times shown are of the tape. DV only.
  --slow-speed auto|1..7   the slow play speed for --retry-slow (and for the re-reads of --double-speed --retry): auto (default) finds the one the deck reads the tape best at, 1 is its fastest, 7 its slowest (slow-fwd-1 to slowest-fwd of --play-mode); several can be the same on a deck, and one it refuses counts as auto
  --keep-raw               keep the raw .dv/.ts next to a rewrapped file

DV / HDV: retrying sections with errors (before the first action; every capture):
  --retry                  the same as --retry-attempts auto (the GUIs' default). Off unless given.
  --retry-attempts auto|auto:N|N
                           retry sections with errors, N re-reads of each at most (1 to 10; 0 = off, the default). auto:N (2 to 10; auto = auto:3): another re-read only if the last one mended something. When the camera reads errors (dirt, a dropout), the capture winds back, reads the section again and keeps the best of every read (DV block by block, HDV GOP by GOP), so the file gets the cleanest copy the tape gives; with a plain N, a section with errors left gets all N. Bad spots close together are re-read in one go. Needs a camera that takes deck commands (start the tape with --play as usual); not with --capture -. Like the other --retry settings, it comes before the first action and applies to every capture.
  --retry-window S         the longest stretch of tape held for one retry, 10 to 3600 seconds (at most 600 with --retry-store ram), or 0 (default): automatic, up to 20 minutes; a value that is set is used as it is (--retry-mode whole is not limited by it)
  --retry-preroll S        how far before a section with errors the deck starts playing again, 1 to 30 seconds, or 0 (default): learned, just enough for how precisely the deck lands (twice the scatter of its landings plus a second to settle; 3 s for reverse search and 6 s for rewind until measured)
  --retry-ignore S         do not re-read errors within S seconds of the start or end of a recording or a scene change, 0 to 600 (default 5; 0 = off): partial frames are normal there, and a deck needs a moment to lock on after PLAY (--retry-ignore-start: the old name)
  --retry-wind auto|search|rew
                           how a retry winds back: search = reverse search (PLAY FAST REVERSE: the tape stays threaded, no unloading and reloading as with stop and rewind, less wear; the search speeds are tried fastest first, those the camera does not have are left out, without one it rewinds), rew = rewind, auto (default) = search, rewind when that is much quicker (a long way back)
  --retry-on any|uncorrected
                           which errors ask for a re-read: any (default; also what the camera concealed) or uncorrected (errors nobody concealed, lost frames)
  --retry-slow             re-read sections with errors in slow motion while the rest of the tape plays at normal speed (turns --retry on; DV only, on a deck with slow motion; --slow-speed sets the speed). With --slow-speed auto the first re-read plays on past its section until the best speed is found, and is repeated once more, on top of the set number, if errors are left. Not with --double-speed, where every re-read is slow anyway.
  --retry-mode auto|section|whole
                           section: rewind as soon as the section with errors is over (quickest for a few bad spots; a lone spot is re-read at once, the more errors follow the more is re-read in one go). whole: read to the end of the recording, then rewind once and re-read from the first error, pass after pass: far fewer rewinds, less deck and tape wear, the file is written at the end and the drive needs room for the tape twice. auto (default): the same as section
  --retry-store auto|ram|file
                           where held tape is kept: auto (default) memory for the first 60 s held, a temporary file next to the output beyond that (deleted afterwards); ram (at most 600 s); file (all of it). whole always uses a file

Analog input (-i svideo | composite) signal path
  Hardware decoder (--decoder hardware, the default): input -> input gain (--video-gain: auto = the chip's automatic gain, with --white-peak) -> converter -> the decoder chip (SAA7113): sync (--sync-mode), colour (--colour-*, --force-colour, --comb-filter, --chroma-delay), brightness detail (--prefilter, --sharpness, --peaking-centre) -> brightness, contrast, saturation, hue (in the chip) -> over USB -> --unlocked -> file
  Software decoder (--decoder software): input -> input gain (--auto-gain on: steered by this program; off: --video-gain N) -> converter (in the decoder chip, which decodes nothing) -> the raw samples over USB -> this program: sync and line and frame time base correction, colour (--delay-line, --chroma-delay, --force-colour), --h-position -> brightness, contrast, saturation -> --unlocked -> file
  Sound: line input -> --audio-gain (in the audio chip) -> file, the same with either decoder.
  Below: [both] = with either decoder, [hw] = hardware decoder only, [sw] = software decoder only; an option for the other decoder is kept and does nothing.

Analog: decoder
  --decoder hardware|software
                           hardware (default): the decoder chip (SAA7113) makes the picture. software: the raw capture image (araw) sends the raw samples and this program decodes them, with line and frame time base correction, also through a tape's damaged or missing vertical sync (PAL and NTSC, S-Video and composite; needs the marvindecode library next to the core; not on phones). Where the software decoder cannot run (PAL-M, PAL-N, PAL-60, NTSC 4.43, NTSC-J, SECAM, no library) the hardware decoder is used and the log says why. If this computer cannot decode in real time (a host buffer rides out stalls of about 3 s), a capture stops before a frame is lost, exit 4, and says so: use the hardware decoder then. Given before the first action, the input comes up on the chosen decoder at once
  --chroma-delay N         [both] shift chroma left (negative) or right, in tenths of a pixel, -40 to 40 (default 0), can be used to fix colour bleeding on edges. Hardware decoder: whole pixels, -30 to 40; software decoder: S-Video only
  --unlocked pass|repeat
                           [both] while sync is lost: pass (default) shows whatever is passed to the input (snow, noise, garbled frames), repeat holds the last frame when there is no input sync. Only relevant for unstable inputs such as tape. The default comes from the settings file's [Analog] unlocked
  --field-order tff|bff    [both] which field starts a frame, and what the file says: tff (default) top field first, bff bottom field first (DV material, such as a DV deck on the analog input)

Analog: picture and sound (both decoders unless marked):
  --brightness N           [both] 0 to 255 (default 128)
  --contrast N             [both] 0 to 127 (default 64)
  --saturation N           [both] 0 to 127 (default 64)
  --hue N                  [hw] -128 to 127 (default 0); works on NTSC only, ignored for PAL and SECAM
  --sharpness N            [hw] 0 to 3 (default 2); the decoder chip has four steps only
  --audio-gain N           [both] the audio chip's line input gain, in tenths of a dB, -345 to 120 in steps of 15 (default 0 = 0 dB)
  --video-gain auto|N      [both] the video input gain: automatic (default), or manual in tenths of a dB, -30 to 60 (-3 to +6 dB), if auto-gain produces undesired results, such as brightness changes
                           with the hardware decoder auto is the chip's own automatic gain; with the software decoder auto is --auto-gain on, and a fixed N needs --auto-gain off
  --auto-gain on|off       [sw] set the input gain of the ADC automatically (default on); off uses --video-gain N. To change the brightness or other properties of the picture, use --brightness, --contrast and --saturation, not the gain
  --white-peak on|off      [hw] the automatic gain turns down where bright parts would clip (default off)
  --force-colour on|off    [both] keep the colour on where the decoder would switch it off (the colour killer): for weak colour that flickers to black and white (default off)

Analog: hardware decoder options (the decoder chip's own; the defaults are its usual settings):
  --sync-mode vtr|tv       how the decoder follows the line sync: vtr (default) for tapes; tv (fast locking) for stable sources such as a camera, broadcast or DVD. On a worn VHS copy tv lost no fewer frames and the picture wobbled more
  --colour-gain auto|N     automatic colour gain (default), or a fixed one, 0 to 127: 0 = 0.5 times, 36 = nominal (1.125), 127 = 7.5 times. Not for SECAM
  --colour-bandwidth narrow|nominal|medium|wide
                           colour detail: 620, 800 (default), 920 or 1000 kHz. Narrow cuts VHS colour noise, wide suits S-Video, broadcast or DVD. Not for SECAM
  --colour-lock auto|nominal|fast
                           how quickly the decoder follows the colour carrier; auto (default) is the standard's own: fast for PAL-M, PAL-N, PAL-60, NTSC 4.43 and NTSC-J. Not for SECAM
  --comb-filter on|off     NTSC only: the chroma comb filter against rainbow patterns on fine detail (default off)
  --prefilter on|off       lift the fine detail of the brightness signal before the sharpening (default off)
  --peaking-centre 4.1|3.8|2.9|2.6
                           the detail size, in MHz, that --sharpness works on (default 4.1); lower suits VHS. Composite only
  The color spellings (--colour-gain as --color-gain, ...) and --peaking-center work too.

Analog: software decoder options (--decoder software):
  --delay-line on|off      PAL delay line: averages the chroma of neighbouring lines, which cancels hue errors (default on). On: less chroma noise; off: more chroma detail
  --h-position N           picture position, in pixels, -40 to 40 (default 0)
  --full-frame on|off      capture full frame video with horizontal and vertical blanking included (default off). The output file is 864 x 628 (PAL) or 864 x 528 (NTSC); ffmpeg cuts the picture out again with crop=720:576:144:46 or crop=720:480:144:38
  --write-raw-samples BASE developer option, with --decoder software: also write the raw samples the software decoder gets, one byte per sample at 13.5 MHz: BASE.pal.y.u8 and BASE.pal.c.u8 (S-Video: luma, chroma) or BASE.pal.cvbs.u8 (composite); ntsc in place of pal for NTSC. They grow by 27 MB (S-Video) or 13.5 MB (composite) a second, from the moment the input comes up, not only while capturing. Decode them offline with ycdec (decode/ycdecode/README.md). Existing files are never written over. Only before the first action

Deck actions (DV/HDV input):
  --rew --ff --play --pause --stop --eject
                           transport command; returns as soon as the deck accepted it (use a wait to wait for the action to complete). Closes an open capture first (the tape keeps running); --stop also stops the tape; --eject stops a moving tape and ejects the cassette (only on a deck that can eject on command: most camcorders cannot, exit 3). DV/HDV input only.
  --play-mode NAME         transport command with any PLAY (search, slow, frame step, reverse) or WIND mode of the AV/C tape spec, like the actions above (closes an open capture first; returns once the deck accepted it). A deck has only some of them: one it refuses or does not have fails with exit 3 (see --list-play-modes). Names (speeds rise left to right: slow 6 is slower than slow 1, fast 6 faster than fast 1):
                             forward:  next-frame slowest-fwd slow-fwd-6 .. slow-fwd-1 x1 ff-1 .. ff-6 fastest-fwd
                             reverse:  prev-frame slowest-rev slow-rev-6 .. slow-rev-1 x1-rev fr-1 .. fr-6 fastest-rev
                             also:     forward forward-pause reverse reverse-pause (PLAY c3 75 / 7d / 65 / 6d: forward = --play, forward-pause = --pause)
                             slow:     tries slow-fwd-1 to slow-fwd-6 and slowest-fwd while the tape plays and takes the one with the least errors in picture and sound, the fastest of similar ones (the log says which and how fast)
                             WIND:     wind-ff wind-rew wind-hs-rew wind-stop (c4 75 / 65 / 45 / 60: = --ff, --rew, high speed rewind, --stop)
  --avc-play OP, --avc-wind OP
                           the same with the operand byte in hex (0x00 to 0xff): PLAY 00 20 c3 OP / WIND 00 20 c4 OP, also for operands without a name
  --seek HH:MM:SS:FF       winds the tape to this timecode and leaves the deck paused there (within a few frames): FF or REW to a few seconds before it (watching the deck's timecode while it winds), then PLAY up to it and PAUSE. --play --capture FILE after it captures from there. Closes an open capture first. Fails with exit 3 when the tape ends first, the deck shows no timecode (blank tape) or it pauses more than 2 s away. DV/HDV input only.
  --where                  prints where the tape is: the deck's state, its timecode and the camera's name. Moves nothing; an open capture stays open (its state and timecode come from the capture then). DV/HDV input only.
  --list-play-modes        asks the deck which of the modes above it has (AV/C SPECIFIC INQUIRY, answered without moving the tape) and prints one line per mode: IMPLEMENTED, NOT IMPLEMENTED, REJECTED or no answer. DV/HDV input only.

Capture and wait:
  --capture PATH           start capturing to PATH; the file format comes from --format, else from the extension, else the default (see --format). It stays open across any number of waits and closes at the next transport action, the next --capture or the end of the arguments, whichever comes first. Put a wait after it, or the end of the arguments is reached at once and the capture closes immediately.
                           A tape that changes format (DV/HDV, PAL/NTSC, HDV 1080i/720p; aspect or audio mode too, except into raw .dv) goes on in a new file in the new format, NAME-0002.EXT and so on (with --split: the next scene number). On a FAT32 drive, which takes no file over 4 GiB, a DV or HDV file goes on in the next one the same way before it gets there; an analog capture stops there, exit 4.
                           PATH - writes the stream to stdout (pipe it into a program): DV as raw DIF, HDV as MPEG-TS, analog as NUT (YUY2 + PCM). --format is ignored; --split is refused; once per command line. If the reader exits or cannot keep up, or the tape changes between DV and HDV, the capture stops, exit 4.
  --wait-any COND[,COND...]
                           block until any condition is met
  --wait-all COND[,COND...]
                           block until all conditions are met
  --wait [COND[,COND...]]  same as --wait-any; bare --wait is --wait-any idle
  Any number of waits can follow each other; they run one after another.

Playout (separate programs):
  Analog playout (S-Video, composite and the audio out of a MovieBox Deluxe, 700-USB or 710-USB): MarvinPlayoutAnalog (MarvinPlayoutAnalog --help).
  DV / HDV playout over FireWire (the unit as a tape deck): MarvinPlayoutDV (MarvinPlayoutDV --help).

Wait conditions (DUR is HH:MM:SS or HH:MM:SS:FF, no leading +; or plain: 80s, 1m30s, 2h, 1h2m3s, or a bare number of seconds such as 80; at most 99:59:59. In HH:MM:SS minutes and seconds are 0-59: write 00:01:00 or 1m, not 00:00:60. timecode= takes only HH:MM:SS:FF):
  idle[=DUR]               the deck was moving after the last transport command and is now stopped or paused, and has stayed still for DUR (default 00:00:05; never less than about 3 s). Met at once if no transport command was sent since the last idle wait and the deck is stopped or paused. DV/HDV input only.
  signal[=DUR]             a signal has been present without a break for DUR (default 00:00:05)
  nosignal[=DUR]           no signal without a break for DUR (default 00:01:00)
  tape-end                 the deck left PLAY by itself after playing the tape forward for a moment: it stopped, or rewound or searched back on its own, as camcorders do at the end of the tape (or someone pressed stop on it). A command from this program (a retry winding back, --stop) is not counted. DV/HDV input only.
  timecode=HH:MM:SS:FF     the deck timecode reaches or passes this value in the direction the tape moves; fails if the deck goes idle first. DV/HDV input only. While winding the deck says its timecode only about once a second, so the tape goes on well past it before a following --stop: to position the tape use --seek.
  wallclock=DUR            DUR of real time has passed since the wait began
  captured=DUR             the file of the open capture is DUR long: frames written, divided by the frame rate. Time without a signal does not count. Counted over the whole capture, not from the start of the wait. Needs an open --capture before it in the arguments; works on every input.
  Analog inputs only allow signal, nosignal, wallclock and captured.
  To the end of a tape: --wait-any tape-end,nosignal=00:01:00. tape-end ends it where the camera stops or rewinds by itself; nosignal where it plays on into blank tape after the last recording (many camcorders do), which tape-end does not see. (A deck that goes on sending one still picture there: tape-end after 15 s, and nosignal counts too.)

How a wait is evaluated (polled about 10 times a second):
  - wallclock, timecode, captured and tape-end latch: once met they stay met for the rest of that wait.
  - idle, signal and nosignal are states: the durations count only inside the current wait (from its start or from when the state began, if later), and under --wait-all they must all be true at the same moment.
  - --wait-any: a condition that is met beats one that failed (timecode when the deck went idle first), whatever the order; the wait fails only when every condition has failed. --wait-all: one failure fails the wait. No camera or no tape fails idle and timecode at once.
  - wallclock counts from the start of the wait, not from the first captured frame: after --play --capture f --wait wallclock=00:00:15 the file is shorter by the time the deck needs to start playing (about 3 s seen). Use captured= for the length of the file.
  - Winding for a duration (--rew/--ff --wait wallclock=00:00:30) depends on the deck's wind speed, so the position reached is not precise; do not use it to position the tape. Many decks report the timecode only while playing or stopped, so timecode waits are most reliable during --play.

Exit codes: 0 ok, 1 usage error, 2 device or bring-up error, 3 deck error, 4 capture ended abnormally (including a file that could not be written completely when it was closed, which gives 4 also after Ctrl-C or a deck error), 5 a capture received no video (nothing written), 130 cancelled (Ctrl-C; also SIGTERM, SIGHUP and SIGQUIT, and closing the console window on Windows: the files are finished first, and a tape this command line started is stopped. A second Ctrl-C quits at once and leaves the files unfinished; the other signals never do. A process killed outright (Task Manager, Stop-Process, taskkill /F, kill -9) can do neither: the files are left unfinished and the tape keeps running). A capture that gets no video, e.g. an empty tape, leaves no file; the later steps still run and the script exits 5 at the end, unless a more severe error (1-4, 130) occurs first.

Examples:
  Capture the whole tape, retrying sections with errors; stops at the end of the tape, or after a minute of blank tape:
    --retry --rew --wait --play --capture tape01.avi --wait-any tape-end,nosignal=00:01:00 --stop
  A clip between two timecodes, then stop the tape:
    --seek 00:14:30:00 --play --capture clip.dv --wait-any timecode=00:21:00:00 --stop
  Where is the tape?
    --where
  Analog: wait for a signal, stop 30 s after it is lost or after 4 hours:
    -i svideo --std pal --capture vhs.mkv --wait-any signal=00:00:05 --wait-any nosignal=00:00:30,captured=04:00:00
  Stop when the deck is idle and the picture has been gone for 10 s:
    --rew --wait --play --capture t.avi --wait-all idle,nosignal=00:00:10

-h, --help, or no arguments at all: this text, followed by the device list. --list-devices: the device list alone (with -d ID: only that unit; --debug: with the debug log). --version: the version.
```

## Analog capture

`-i svideo` and `-i composite` capture through our own analog images: `acap` (the decoder chip's
picture, BT.656) by default, `araw` (raw samples, decoded by this program) with `--decoder
software` (PAL, NTSC, NTSC 4.43 and PAL-60, S-Video and composite; not on phones). The software decoder keeps fields and frames
coming through a tape's damaged or missing vertical sync (it coasts on the line count); where it
is not locked to the source at all (snow, a blank stretch between recordings, the first fields
after the sync comes back) its frames show what `unlocked` / `--unlocked` says (below).
What a frame shows when parts of it are lost (lost USB packets, damaged lines) follows the
settings file's `[Analog]` keys: `conceal_heavy_percent` (50: more than this share of rows bad
counts as heavy), `conceal_light` (patch: the bad rows from the frame before), `conceal_heavy`
(repeat: the frame before whole), `conceal_missing` (repeat), `conceal_novideo` (black); each one
of `patch`, `repeat`, `black`, `pass`. `unlocked` (pass or repeat; default pass) is what frames
show while the video decoder has lost the vertical sync (tape snow, no sync between recordings, a
rolling picture): the default of `--unlocked`.

**Loop-through:** on a unit with analog outputs (MovieBox Deluxe, 700-USB, 710-USB), the input also
appears on its composite and S-Video outputs while an analog capture with the hardware decoder is set up
(for a TV beside the capture); the software decoder leaves them dark. `[Analog] loop_through=0` turns it off.

## Analog playout: MarvinPlayoutAnalog

Analog playout is a separate program, `MarvinPlayoutAnalog`, installed next to `MarvinCaptureCLI`
(`MarvinPlayoutAnalog --help` prints all its options, in sections). It plays a file, or a stream on
stdin (`-`), out of the analog outputs (S-Video, composite and the audio out at once) of a MovieBox
Deluxe, 700-USB or 710-USB, on our `aplay` image; `--bars` shows the image's own colour bars instead.
It takes the unit for itself; capture on another unit with `MarvinCaptureCLI` at the same time:

```
MarvinPlayoutAnalog -d usb:1-8 clip.mkv
MarvinCaptureCLI -d usb:1-10 -i svideo --capture copy.mkv --wait-any nosignal=00:00:10
```

The picture must be 720 x 576 at 25 fps or 720 x 480 at 29.97 fps (no scaling): uncompressed
(yuyv422, uyvy422, yuv422p, yuv420p, yuv411p), DV, MPEG-2 or FFV1, in NUT, Matroska, AVI, MOV, MPEG-TS
or raw DV; the sound PCM s16, FLAC or MP2 at any rate (resampled to 48 kHz). Anything else goes
through ffmpeg into a pipe:

```
ffmpeg -i in.mp4 -vf scale=720:576,fps=25 -c:v rawvideo -pix_fmt yuyv422 -c:a pcm_s16le -ar 48000 -f nut - | MarvinPlayoutAnalog -
```

`--std` picks the standard the video encoder (ADV7179) makes (pal, pal-n for 576 lines; ntsc,
ntsc-j, pal-60, ntsc-443 for 480; default from the picture's height); `--output`, `--pedestal`, the
luma / chroma filters, `--mono`, `--no-burst`, `--wss` / `--cgms` and the others are the encoder's own
settings, `--volume` / `--mute-audio` the audio codec's. `--loop` plays a file over and over, `--hold
SEC` keeps the last frame up after the end, `--duration` stops after a time. The fields go out in the
file's order (`--field-order auto`); `tff` / `bff` override it. Exit codes: 0 played, 1
usage error or the input cannot be played, 2 device error, 130 Ctrl+C. Details:
[fpga-aplay.md](reference/fpga-aplay.md), [playout.md](reference/playout.md).

## DV playout: MarvinPlayoutDV

DV / HDV playout over FireWire (the unit as a virtual tape deck, on our `dvout` image) is a separate
program, `MarvinPlayoutDV FILE` (`--help` for its options), installed next to `MarvinCaptureCLI`; see
[playout.md](reference/playout.md).

## FPGA images

`MarvinCaptureCLI` loads MarvinCapture's own FX2 firmware and FPGA images. The images are
looked for in this order: the folder set with `marvin_set_firmware_dir()`, the settings key
`Paths/firmware_dir`, `firmware/` next to the core library, `firmware/` next to the executable,
then, in a development build, the source tree (`fpga/<image>/out/<name>.rbf`). See [usage.md](usage.md#fpga-images-and-firmware).

## Android (Termux)

The CLI from the Android build (`scripts/build-android-native.sh`: `MarvinCaptureCLI` and
`libmarvin-core.so` in `build/android-arm64-v8a/dist`, copied together into Termux's home)
runs in [Termux](https://termux.dev). Android does not let a program list or open
`/dev/bus/usb` itself; the Termux:API app (package `termux-api`) opens the device after you
allow it and hands the command an open file descriptor, which `-d fd:N` takes:

```sh
termux-usb -l                              # e.g. ["/dev/bus/usb/001/002"]
termux-usb -r /dev/bus/usb/001/002         # once per plug-in: Android asks for permission
cat > capture.sh <<'EOF'
#!/data/data/com.termux/files/usr/bin/sh
# termux-usb runs this with the descriptor as the first argument
cd "$HOME/marvin" && exec ./MarvinCaptureCLI -d "fd:$1" --capture /sdcard/Movies/tape01.dv --wait nosignal=00:00:30
EOF
chmod +x capture.sh
termux-usb -e ./capture.sh /dev/bus/usb/001/002
```

With `-E`, termux-usb puts the descriptor into the environment variable `TERMUX_USB_FD`
instead (`-d "fd:$TERMUX_USB_FD"`). The descriptor belongs to that one command: run the whole
capture inside it. Writing to the shared `Movies/` folder needs `termux-setup-storage` once.

## Running the GUI from a shell

`MarvinCaptureGUI.exe` is a GUI-subsystem program, so PowerShell returns to the
prompt immediately and its console output (for example `--debug`) interleaves
with the prompt. Pipe the output to make the shell wait until the app exits and
to keep the output in order:

```powershell
.\MarvinCaptureGUI.exe --debug | Out-Host
.\MarvinCaptureGUI.exe --debug 2>&1 | Tee-Object gui.log   # also save a log
```

With stdout redirected or piped the app writes to that; otherwise it attaches
to the parent console. Started from Explorer there is no output.
Add `--exit-when-done` to close the window when the command-line steps finish;
the process exit code is the one listed in the help text (the CLI always exits
when done).

## Log file and stopping

Every run that opens a device writes a log where the GUI keeps its own (the system's temporary
folder, `MarvinCaptureCLI-....log`, removed after 7 days), with the core's info lines that the
terminal shows only with `--debug`. Its path is printed at the start (`Log: ...`) and again at the
end when the run failed: attach it to a bug report. `--log FILE` still writes the terminal's lines
to a file of your choice as well.

Ctrl+C (or closing the console window) stops cleanly: an open capture is finished and complete,
a moving tape is stopped, and the exit code is 130. Killing the process hard (Task Manager,
`kill -9`, `taskkill /F`) leaves both unfinished. On macOS and Linux `kill N` (SIGTERM) stops a
run in the background the same clean way; on Windows a run has to be stopped with Ctrl+C in its
own console window (or by closing that window).

## Progress and summary

While capturing, the CLI rewrites one status line on stderr, e.g.
`REC 00:01:02:03  scene 1  12.5 MB  4 s  err 2  missed 0` (and while `--retry` works on a
section, e.g. `Retry 1/2: rewinding 14s, 5 bad frames`). While the signal is gone it says for
how long (counted from the capture's start or its last frame), e.g.
`REC 00:01:02:03  (no signal 0:42)  scene 1 ...`, so a `nosignal=` wait can be
seen counting. `err` counts frames
with errors (damaged DV/HDV data, see [usage.md](usage.md)); `missed` counts frames missing
from the output. Analog: frames written while the video decoder had no signal or lost the
vertical sync (snow; what they show is `--unlocked`'s choice) are counted as `no sync N` at the
end of the line, `(sync lost)` says the decoder lost the sync on a signal, and a warning line says
when such a stretch begins and ends. When a capture ends, a line stays on screen with the totals,
e.g. `Frames 1,234, with errors 2, missed 0; 1.5 GB in 1 file` (analog with such frames:
`..., missed 0, without sync 500; ...`). Errors do not change the exit code.
