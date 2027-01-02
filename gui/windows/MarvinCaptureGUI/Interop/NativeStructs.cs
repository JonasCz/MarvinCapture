using System.Runtime.InteropServices;

namespace PinnacleCapture.Interop;

// Blittable, sequential-layout mirrors of every struct in marvin_api.h.
//
// Convention from the header: structs the caller fills or receives start
// with a `size` field the caller must set to sizeof() as it compiled the
// struct; the library rejects an unrecognised size (MARVIN_ERR_ABI) instead of
// reading past the end. Every constructor below sets `size` accordingly.
//
// Fixed-size embedded C strings (char[N], not char*) are declared as
// `fixed byte` buffers and accessed through the Utf8Fixed helper via the
// string-typed properties below, never marshalled directly.

public static class MarvinLimits
{
    public const int PathMax = 1024;
    public const int NameMax = 64;
    public const int TextMax = 256;
    public const int OptHelpMax = 512;  // MARVIN_OPT_HELP_MAX: the help texts of marvin_format_options_t
}

[StructLayout(LayoutKind.Sequential)]
public unsafe struct MarvinDeviceInfo
{
    public uint Size;
    public fixed byte IdBuf[MarvinLimits.NameMax];
    public fixed byte NameBuf[MarvinLimits.NameMax];
    public fixed byte SerialBuf[MarvinLimits.NameMax];
    public ushort Vid;
    public ushort Pid;
    public MarvinDevState State;
    public uint OwnerPid;
    public uint Reserved0;
    public int HubDepth; // hubs between the computer and the device: 0 direct, >0 behind a hub, -1 unknown

    public string Id { get { fixed (byte* p = IdBuf) return Utf8Fixed.Get(p, MarvinLimits.NameMax); } }
    public string Name { get { fixed (byte* p = NameBuf) return Utf8Fixed.Get(p, MarvinLimits.NameMax); } }
    public string Serial { get { fixed (byte* p = SerialBuf) return Utf8Fixed.Get(p, MarvinLimits.NameMax); } }

    public static MarvinDeviceInfo Create()
    {
        var d = new MarvinDeviceInfo();
        d.Size = (uint)sizeof(MarvinDeviceInfo);
        return d;
    }
}

[StructLayout(LayoutKind.Sequential)]
public unsafe struct MarvinControlInfo
{
    public uint Size;
    public fixed byte LabelBuf[MarvinLimits.NameMax];
    public int Min, Max, Step, Def;
    public int Value;
    public int Enabled;

    public string Label { get { fixed (byte* p = LabelBuf) return Utf8Fixed.Get(p, MarvinLimits.NameMax); } }

    public static MarvinControlInfo Create()
    {
        var c = new MarvinControlInfo();
        c.Size = (uint)sizeof(MarvinControlInfo);
        return c;
    }
}

[StructLayout(LayoutKind.Sequential)]
public unsafe struct MarvinFormatInfo
{
    public uint Size;
    public MarvinFormat Format;
    public MarvinKind Kind;
    public fixed byte LabelBuf[MarvinLimits.NameMax];
    public fixed byte ExtensionBuf[16];
    public int SupportsTitle;
    public int SupportsSceneSplit;
    public int SupportsRetry;       // DV / HDV: MarvinCaptureOpts.Retry applies
    public int IsDefault;
    // Appended (the core takes the old size too): the file stores a display aspect (raw .dv / .m2t do not).
    public int SupportsAspect;
    // Appended: the format always splits into scenes (HDV MOV / MKV); the option shows checked and disabled.
    public int SceneSplitForced;

    public string Label { get { fixed (byte* p = LabelBuf) return Utf8Fixed.Get(p, MarvinLimits.NameMax); } }
    public string Extension { get { fixed (byte* p = ExtensionBuf) return Utf8Fixed.Get(p, 16); } }

    public static MarvinFormatInfo Create()
    {
        var f = new MarvinFormatInfo();
        f.Size = (uint)sizeof(MarvinFormatInfo);
        return f;
    }
}

[StructLayout(LayoutKind.Sequential)]
public unsafe struct MarvinCaptureOpts
{
    public uint Size;
    public fixed byte PathBuf[MarvinLimits.PathMax];
    public MarvinFormat FormatAnalog;
    public MarvinFormat FormatDv;
    public MarvinFormat FormatHdv;
    public fixed byte TitleBuf[MarvinLimits.TextMax];
    public MarvinAspect Aspect;
    public int SceneSplit;
    public int IdleStopMinutes;
    public int Retry;           // DV/HDV with StartDeck: re-read bad sections (was the pass count)
    public int StartDeck;
    public int KeepRaw;
    // Appended in ABI v2:
    public int RewindFirst;     // "Play and capture": rewind to the start of the tape first
    public uint FirstNumber;    // >= 1: every file is "base-NNNN.ext", counting up per scene from here
    public int MaxDurationMinutes; // stop after this long of capture time, signal/data or not; 0 = never
    public fixed byte TsExtensionBuf[8]; // raw HDV file extension: empty = "m2t" (the GUI leaves it empty)
    // Appended later (the core takes the old size too): the format settings, see marvin_format_options().
    public int Deinterlace;     // H.264 / HEVC: a MarvinDeinterlace (default DoubleRate)
    public int VideoQuality;    // H.264 / HEVC: 0 (best) .. 51 (smallest), like a CRF (default 18)
    public int Ffv1Compression; // FFV1: a MarvinFfv1Compression (default Fast)
    // Appended later: the display aspect of HDV files (Aspect is that of analog and DV files).
    public MarvinAspect AspectHdv;
    // Appended later: how Retry works (0 = the core's default; marvin_retry_setting_range()).
    public int RetryAttempts;   // re-reads of one bad section: Native.RetryAttemptsValue()
    public int RetryWindowS;    // longest stretch of tape held in memory, 10..600 s
    public int RetryTrigger;    // a MarvinRetryOn
    public int RetryPrerollS;   // PLAY starts this long before a section, 1..30 s
    public int RetryMode;       // a MarvinRetryMode
    public int RetryStorage;    // a MarvinRetryStorage
    // Appended later: damage in the first this many seconds of a capture is not re-read, 0..600 (0 = off).
    public int RetryIgnoreS;
    // Appended later: how a retry winds back, a MarvinRetryBack (0 = automatic).
    public int RetryWind;
    // Appended later: DV played in slow motion, written at normal speed.
    public int SlowPlay;
    // Appended later: re-reads in slow motion, and the speed for it and SlowPlay (0 = automatic); Native.RepairApply() sets them.
    public int RetrySlow;
    public int SlowPlaySpeed;
    // Appended later: format settings.
    public int PcmAudio;        // HDV MOV / MKV: MP2 audio decoded to PCM, 0 / 1, -1 = the format's default (MOV 1, MKV 0)
    public int TimecodeTrack;   // DV / HDV MOV: the tape's timecode as a track, HDV MKV: as a tag; 0 / 1 (default 1)

    public string Path
    {
        get { fixed (byte* p = PathBuf) return Utf8Fixed.Get(p, MarvinLimits.PathMax); }
        set { fixed (byte* p = PathBuf) Utf8Fixed.Set(p, MarvinLimits.PathMax, value); }
    }

    public string Title
    {
        get { fixed (byte* p = TitleBuf) return Utf8Fixed.Get(p, MarvinLimits.TextMax); }
        set { fixed (byte* p = TitleBuf) Utf8Fixed.Set(p, MarvinLimits.TextMax, value); }
    }

    public static MarvinCaptureOpts Create()
    {
        var o = new MarvinCaptureOpts();
        o.Size = (uint)sizeof(MarvinCaptureOpts);
        return o;
    }
}

/// <summary>
/// marvin_format_options_t: which of the format settings (deinterlace, quality, FFV1 compression)
/// apply to a format, with the core's labels, ranges, defaults and help texts. A GUI shows one
/// control per Has* flag and nothing else.
/// </summary>
[StructLayout(LayoutKind.Sequential)]
public unsafe struct MarvinFormatOptions
{
    public uint Size;
    public int HasQuality;
    public int HasDeinterlace;
    public int HasFfv1Compression;

    public int QualityMin, QualityMax, QualityDefault;
    public int QualityLowerIsBetter;
    public fixed byte QualityLabelBuf[MarvinLimits.NameMax];
    public fixed byte QualityLowLabelBuf[MarvinLimits.NameMax];
    public fixed byte QualityHighLabelBuf[MarvinLimits.NameMax];
    public fixed byte QualityHelpBuf[MarvinLimits.OptHelpMax];

    public int DeinterlaceDefault;
    public fixed byte DeinterlaceLabelBuf[MarvinLimits.NameMax];
    public fixed byte DeinterlaceKeepLabelBuf[MarvinLimits.NameMax];
    public fixed byte DeinterlaceDoubleLabelBuf[MarvinLimits.NameMax];
    public fixed byte DeinterlaceKeepHelpBuf[MarvinLimits.OptHelpMax];
    public fixed byte DeinterlaceDoubleHelpBuf[MarvinLimits.OptHelpMax];

    public int Ffv1Default;
    public fixed byte Ffv1LabelBuf[MarvinLimits.NameMax];
    public fixed byte Ffv1FastLabelBuf[MarvinLimits.NameMax];
    public fixed byte Ffv1SmallerLabelBuf[MarvinLimits.NameMax];
    public fixed byte Ffv1SmallestLabelBuf[MarvinLimits.NameMax];
    public fixed byte Ffv1HelpBuf[MarvinLimits.OptHelpMax];

    public fixed byte NoteBuf[MarvinLimits.OptHelpMax];

    public int HasPcmAudio;
    public int PcmAudioDefault;
    public fixed byte PcmAudioLabelBuf[MarvinLimits.NameMax];
    public fixed byte PcmAudioHelpBuf[MarvinLimits.OptHelpMax];
    public int HasTimecodeTrack;
    public int TimecodeTrackDefault;
    public fixed byte TimecodeTrackLabelBuf[MarvinLimits.NameMax];
    public fixed byte TimecodeTrackHelpBuf[MarvinLimits.OptHelpMax];

    public string QualityLabel { get { fixed (byte* p = QualityLabelBuf) return Utf8Fixed.Get(p, MarvinLimits.NameMax); } }
    public string QualityLowLabel { get { fixed (byte* p = QualityLowLabelBuf) return Utf8Fixed.Get(p, MarvinLimits.NameMax); } }
    public string QualityHighLabel { get { fixed (byte* p = QualityHighLabelBuf) return Utf8Fixed.Get(p, MarvinLimits.NameMax); } }
    public string QualityHelp { get { fixed (byte* p = QualityHelpBuf) return Utf8Fixed.Get(p, MarvinLimits.OptHelpMax); } }
    public string DeinterlaceLabel { get { fixed (byte* p = DeinterlaceLabelBuf) return Utf8Fixed.Get(p, MarvinLimits.NameMax); } }
    public string DeinterlaceKeepLabel { get { fixed (byte* p = DeinterlaceKeepLabelBuf) return Utf8Fixed.Get(p, MarvinLimits.NameMax); } }
    public string DeinterlaceDoubleLabel { get { fixed (byte* p = DeinterlaceDoubleLabelBuf) return Utf8Fixed.Get(p, MarvinLimits.NameMax); } }
    public string DeinterlaceKeepHelp { get { fixed (byte* p = DeinterlaceKeepHelpBuf) return Utf8Fixed.Get(p, MarvinLimits.OptHelpMax); } }
    public string DeinterlaceDoubleHelp { get { fixed (byte* p = DeinterlaceDoubleHelpBuf) return Utf8Fixed.Get(p, MarvinLimits.OptHelpMax); } }
    public string Ffv1Label { get { fixed (byte* p = Ffv1LabelBuf) return Utf8Fixed.Get(p, MarvinLimits.NameMax); } }
    public string Ffv1FastLabel { get { fixed (byte* p = Ffv1FastLabelBuf) return Utf8Fixed.Get(p, MarvinLimits.NameMax); } }
    public string Ffv1SmallerLabel { get { fixed (byte* p = Ffv1SmallerLabelBuf) return Utf8Fixed.Get(p, MarvinLimits.NameMax); } }
    public string Ffv1SmallestLabel { get { fixed (byte* p = Ffv1SmallestLabelBuf) return Utf8Fixed.Get(p, MarvinLimits.NameMax); } }
    public string Ffv1Help { get { fixed (byte* p = Ffv1HelpBuf) return Utf8Fixed.Get(p, MarvinLimits.OptHelpMax); } }
    public string Note { get { fixed (byte* p = NoteBuf) return Utf8Fixed.Get(p, MarvinLimits.OptHelpMax); } }
    public string PcmAudioLabel { get { fixed (byte* p = PcmAudioLabelBuf) return Utf8Fixed.Get(p, MarvinLimits.NameMax); } }
    public string PcmAudioHelp { get { fixed (byte* p = PcmAudioHelpBuf) return Utf8Fixed.Get(p, MarvinLimits.OptHelpMax); } }
    public string TimecodeTrackLabel { get { fixed (byte* p = TimecodeTrackLabelBuf) return Utf8Fixed.Get(p, MarvinLimits.NameMax); } }
    public string TimecodeTrackHelp { get { fixed (byte* p = TimecodeTrackHelpBuf) return Utf8Fixed.Get(p, MarvinLimits.OptHelpMax); } }

    public static MarvinFormatOptions Create()
    {
        var o = new MarvinFormatOptions();
        o.Size = (uint)sizeof(MarvinFormatOptions);
        return o;
    }
}

[StructLayout(LayoutKind.Sequential)]
public unsafe struct MarvinUpdateInfo
{
    public const int NotesMax = 2048;

    public uint Size;
    public int Available;               // 1: latest is newer than current
    public fixed byte CurrentBuf[MarvinLimits.NameMax];
    public fixed byte LatestBuf[MarvinLimits.NameMax];
    public fixed byte DownloadUrlBuf[MarvinLimits.PathMax];
    public fixed byte NotesBuf[NotesMax];

    public string Current { get { fixed (byte* p = CurrentBuf) return Utf8Fixed.Get(p, MarvinLimits.NameMax); } }
    public string Latest { get { fixed (byte* p = LatestBuf) return Utf8Fixed.Get(p, MarvinLimits.NameMax); } }
    public string DownloadUrl { get { fixed (byte* p = DownloadUrlBuf) return Utf8Fixed.Get(p, MarvinLimits.PathMax); } }
    public string Notes { get { fixed (byte* p = NotesBuf) return Utf8Fixed.Get(p, NotesMax); } }

    public static MarvinUpdateInfo Create()
    {
        var u = new MarvinUpdateInfo();
        u.Size = (uint)sizeof(MarvinUpdateInfo);
        return u;
    }
}

[StructLayout(LayoutKind.Sequential)]
public unsafe struct MarvinOutputCheck
{
    public uint Size;
    public ulong FreeBytes;
    public ulong MinutesLeft;
    public int Fat32;
    public int Collision;
    public fixed byte FirstPathBuf[MarvinLimits.PathMax];
    public fixed byte MessageBuf[MarvinLimits.TextMax];
    public int LowSpace;           // free space known and below the core's 25 GiB threshold

    public string FirstPath { get { fixed (byte* p = FirstPathBuf) return Utf8Fixed.Get(p, MarvinLimits.PathMax); } }
    public string Message { get { fixed (byte* p = MessageBuf) return Utf8Fixed.Get(p, MarvinLimits.TextMax); } }

    public static MarvinOutputCheck Create()
    {
        var c = new MarvinOutputCheck();
        c.Size = (uint)sizeof(MarvinOutputCheck);
        return c;
    }
}

[StructLayout(LayoutKind.Sequential)]
public unsafe struct MarvinStatusSnapshot
{
    public uint Size;
    public MarvinState State;
    public MarvinStatus LastError;
    public fixed byte ErrorTextBuf[MarvinLimits.TextMax];

    public MarvinInput Input;
    public MarvinKind StreamKind;
    public int Signal;
    public int Is60Hz;
    public int Width, Height;
    public int DarNum, DarDen;
    public MarvinStd DetectedStd;

    public MarvinDeckState Deck;
    public int DeckBusy;
    public fixed byte TimecodeBuf[16];
    public fixed byte RecDatetimeBuf[32];
    public int TapePercent;

    public int RetryAttempt;        // the attempt on the current section (1-based), 0 = none
    public int RetryAttempts;       // the configured maximum, 0 = the capture does not retry
    public int Scene;
    public fixed byte CurrentFileBuf[MarvinLimits.PathMax];
    public double ElapsedS;
    public ulong Frames;
    public ulong FramesDropped;
    public ulong FramesDamaged;     // analog: dropped frames that arrived short; DV: units that could not be parsed as a frame (not the frames with errors)
    public ulong LostBlocks;        // diagnostic only, not shown (frames_error / frames_dropped say what a loss did)
    public ulong TsErrors;          // HDV: packets that set discontinuity_indicator (not continuity errors)
    public ulong BytesWritten;
    public ulong WriterBacklog;
    public ulong WriterBacklogMax;
    public double IdleS;

    public float AudioPeakDb0, AudioPeakDb1;
    public float AudioRmsDb0, AudioRmsDb1;

    // Appended by the engine workstream (ABI v2):
    public ulong DiskFreeBytes;     // at the capture's (or the hinted) output folder
    public double EstSecondsLeft;   // capture time left at the chosen format's rate; < 0 = unknown
    public int DiskLow;             // < 1 h or < 50 GB left

    // Appended later (still ABI-compatible): what the core is doing / waiting for.
    public fixed byte DetailBuf[MarvinLimits.TextMax];
    public int ProgressPercent;     // of the current PREPARING step, or -1
    public int CameraPresent;       // DV/HDV: 1 a camera answered, 0 none, -1 n/a or not known yet

    // Appended later: frames/audio blocks the disk writer's queue had to refuse.
    public ulong WriteDropped;

    // Appended later: seconds until the capture stops by itself, -1 = no such limit / not capturing.
    public double IdleStopRemainingS;   // the no-signal timeout (counts down while there is no signal)
    public double DurationRemainingS;   // the capture time limit of the current pass (restarts with each pass)

    // Appended later: frame error statistics (see marvin_api.h for what counts as an error).
    // Frames / FramesDropped / FramesError are the totals (since capture start, or session start
    // while not capturing); the Clip* ones restart with every output file.
    public ulong FramesError;
    public ulong ClipFrames;
    public ulong ClipFramesError;
    public ulong ClipFramesDropped;
    public ulong ErrVideoBlocks;    // Err*Blocks: diagnostic only, not shown
    public ulong ErrAudioBlocks;
    public ulong ErrMissingBlocks;

    // Appended later: sizes and the time-left estimate (see marvin_api.h for the rate sources).
    public ulong ClipBytesWritten;
    public ulong TotalBytesWritten;
    public double EstBytesPerHour;
    public int EstRateSource;       // 0 nominal, 1 learned FFV1 rate, 2 measured

    // Appended later: video format (frame rate fraction, interlaced flag, short label such as "PAL", "1080i25").
    public int VideoFpsNum;
    public int VideoFpsDen;
    public int VideoInterlaced;
    public fixed byte VideoLabelBuf[16];

    // Appended later: how the last capture ended (see marvin_stop_reason_t).
    public MarvinStopReason StopReason;
    public double StopCapturedS;
    public fixed byte StopTextBuf[MarvinLimits.TextMax];
    public int StopNoVideoValue;    // 1: the capture ended without any video; no file was left

    // Appended later: the running capture's own limits (0 = off / no capture), whoever started it,
    // and the files it has put video into so far.
    public int CaptureWithDeck;       // 1: it drives the deck (start_deck)
    public uint CaptureFiles;
    public double CaptureIdleStopS;   // the no-signal timeout in seconds
    public double CaptureDurationS;   // the capture time limit in seconds

    // Appended later: the retry of bad sections (see marvin_api.h), and the camera's name.
    public int RetryOn;
    public MarvinRetryPhase RetryPhase;
    public double RetryHeldS;
    public double RetrySectionS;
    public uint RetryBad;
    public ulong RetrySections;
    public ulong RetryFixed;
    public ulong RetryPartly;
    public ulong RetryFailed;
    public ulong RetryMended;
    public ulong RetryRewinds;
    public double RetryWindSpeed;
    public fixed byte CameraNameBuf[96];
    public int RetryWholeTape;      // 1 while the whole tape is held (whole-tape mode)
    public ulong RetrySpoolBytes;   // the temporary file's size
    // Appended later: winds back by reverse search, its AV/C PLAY operand (0 = none), its speed.
    public ulong RetrySearches;
    public uint RetrySearchOp;
    public double RetrySearchSpeed;
    // Appended later: the deck ejects on command (1), not (0), not known yet (-1).
    public int DeckCanEject;
    // Appended later: the deck left PLAY by itself (the end of the tape); 0 again after our next command.
    public int DeckLeftPlay;
    // Appended later: analog host buffer (percent full, lag, 0 keeps up / 1 behind / 2 cannot).
    public int AnalogBufferPercent;
    public uint AnalogBufferLagMs;
    public int AnalogBehind;
    // Appended later: StreamKind is meaningful (the first frame of this input was seen).
    public int StreamKindKnown;
    // Appended later: analog frames written while the decoder was unlocked (no signal, tape snow),
    // total and current file, and whether the latest frame was one. marvin_format_frames() shows them.
    public ulong FramesUnlocked;
    public ulong ClipFramesUnlocked;
    public int VideoUnlocked;
    // Appended later: frame counters by cause, the 5-minute error window, the frozen totals after a
    // capture (marvin_api.h "Frame counters by cause"). marvin_format_frames_detail() shows them.
    public ulong FramesUnlockedRepeated;
    public ulong FramesLostTransfer;
    public ulong AudioFillSamples;
    public ulong AudioLongGaps;
    public double SourceSpeed;
    public ulong WindowFrames;
    public ulong WindowFramesError;
    public uint WindowSize;
    public int WindowValid;
    public int CountersFrozen;
    public double CountersAgeS;
    public long CaptureEndTime;
    // the device buffer over the last 5 minutes (marvin_api.h): peak / average percent, -1 not known
    public int DeviceBufferPeak;
    public int DeviceBufferAvg;
    // Appended later: the deck has slow motion: 1 yes, 0 no, -1 not known yet.
    public int DeckSlowPlay;
    // Appended later: the playback speeds the deck does not have, bit i = marvin_deck_speed_label(i).
    public uint DeckSpeedMissing;
    // Appended later, DV / HDV: the frames with video errors and with audio errors (a frame with both is in
    // both): capture, current file, last 5 minutes. marvin_format_frames_detail() shows them.
    public ulong FramesErrorVideo;
    public ulong FramesErrorAudio;
    public ulong ClipFramesErrorVideo;
    public ulong ClipFramesErrorAudio;
    public ulong WindowFramesErrorVideo;
    public ulong WindowFramesErrorAudio;
    // Appended later: the running or last capture's title, else its file name (FormatCaptureNotification).
    public fixed byte CaptureTitleBuf[MarvinLimits.TextMax];
    // Appended later: the totals count since ResetCounters.
    public int CountersReset;
    // Appended later: the slow play a capture plays in (marvin_slow_state_t, number, measured speed); in the status texts.
    public int DeckSlowState;
    public int DeckSlowMode;
    public double DeckSlowSpeed;
    // Appended later, DV: blocks and bad blocks per drum head, [video A, video B, audio A, audio B] (uint64_t [2][2]
    // in C): totals, then the current file. marvin_format_frames_detail() shows them.
    public fixed ulong HeadBlocks[4];
    public fixed ulong HeadBad[4];
    public fixed ulong ClipHeadBlocks[4];
    public fixed ulong ClipHeadBad[4];
    // Appended later: bytes per second over USB (last 5 minutes), -1 not known; the open unit's name.
    public double UsbBytesPerS;
    public fixed byte DeviceNameBuf[MarvinLimits.NameMax];
    // Appended later: the last file the last capture saved (whole path), "" for none; Native.FormatSavedFile is its text.
    public fixed byte SavedFileBuf[MarvinLimits.PathMax];
    // Appended later: DV / HDV frames lost on the way that a retry recovered, whether one ran, frames repeated for a
    // lost picture. marvin_format_frames_detail() shows them.
    public ulong FramesLostMended;
    public int FramesLostRetry;
    public ulong FramesRepeatedLost;
    // Appended later: retry: frames of the tape that are missing, and 1 when it gave up for the rest of the capture (2: it waits for new tape).
    public ulong RetryMissing;
    public int RetryPaused;
    // Appended later: what is known about how the deck winds (Native.FormatDeckLearned), and 1 while ResetDeckLearned is allowed.
    public fixed byte DeckLearnedBuf[MarvinLimits.TextMax];
    public int DeckLearnedReset;
    // Appended later: the measured speeds of the slow play modes (Native.FormatDeckSpeedLabel).
    public fixed double DeckSlowSpeeds[7];
    // Appended later: 1 SP, 2 LP, 3 DVCAM (Native.FormatSignal shows it).
    public int DvTapeSpeed;
    // Appended later: HDV: frames in dropouts that no retry could read (the core's texts say so).
    public ulong RetryUnread;

    public string SavedFile { get { fixed (byte* p = SavedFileBuf) return Utf8Fixed.Get(p, MarvinLimits.PathMax); } }

    public string CameraName { get { fixed (byte* p = CameraNameBuf) return Utf8Fixed.Get(p, 96); } }

    public string ErrorText { get { fixed (byte* p = ErrorTextBuf) return Utf8Fixed.Get(p, MarvinLimits.TextMax); } }
    public string VideoLabel { get { fixed (byte* p = VideoLabelBuf) return Utf8Fixed.Get(p, 16); } }
    public bool StopNoVideo => StopNoVideoValue != 0;
    public string StopText { get { fixed (byte* p = StopTextBuf) return Utf8Fixed.Get(p, MarvinLimits.TextMax); } }
    public string Detail { get { fixed (byte* p = DetailBuf) return Utf8Fixed.Get(p, MarvinLimits.TextMax); } }
    public string Timecode { get { fixed (byte* p = TimecodeBuf) return Utf8Fixed.Get(p, 16); } }
    public string RecDatetime { get { fixed (byte* p = RecDatetimeBuf) return Utf8Fixed.Get(p, 32); } }
    public string CurrentFile { get { fixed (byte* p = CurrentFileBuf) return Utf8Fixed.Get(p, MarvinLimits.PathMax); } }

    public static MarvinStatusSnapshot Create()
    {
        var s = new MarvinStatusSnapshot();
        s.Size = (uint)sizeof(MarvinStatusSnapshot);
        return s;
    }
}

[StructLayout(LayoutKind.Sequential)]
public unsafe struct MarvinEvent
{
    public uint Size;
    public MarvinEventKind Kind;
    public int A;
    public fixed byte TextBuf[MarvinLimits.PathMax];

    public string Text { get { fixed (byte* p = TextBuf) return Utf8Fixed.Get(p, MarvinLimits.PathMax); } }

    public static MarvinEvent Create()
    {
        var e = new MarvinEvent();
        e.Size = (uint)sizeof(MarvinEvent);
        return e;
    }
}

/// <summary>
/// Mirrors marvin_frame_t. `plane[3]` is `const uint8_t*[3]` in C -- real
/// pointers, not embedded fixed-size data -- so these are plain IntPtr
/// fields (sequential layout gives the same in-memory shape as a C array of
/// 3 pointers) rather than a `fixed` buffer.
/// </summary>
[StructLayout(LayoutKind.Sequential)]
public unsafe struct MarvinFrame
{
    public uint Size;
    public ulong Seq;
    public int Width, Height;
    public int ChromaShiftX;
    public int ChromaShiftY;
    public nint Plane0, Plane1, Plane2;
    public int Stride0, Stride1, Stride2;
    public MarvinMatrix Matrix;
    public int FullRange;
    public int DarNum, DarDen;
    public int Interlaced;
    public int TopFieldFirst;
    public double PresentTime;

    public nint PlaneAt(int i) => i switch { 0 => Plane0, 1 => Plane1, 2 => Plane2, _ => 0 };
    public int StrideAt(int i) => i switch { 0 => Stride0, 1 => Stride1, 2 => Stride2, _ => 0 };

    public static MarvinFrame Create()
    {
        var f = new MarvinFrame();
        f.Size = (uint)sizeof(MarvinFrame);
        return f;
    }
}

/// <summary>marvin_script_settings_t: the settings a command line gave before its first action.</summary>
[StructLayout(LayoutKind.Sequential)]
public unsafe struct MarvinScriptSettings
{
    public uint Size;
    public int HasInput;
    public MarvinInput Input;
    public int HasStd;
    public MarvinStd Std;
    public int HasFormatAnalog;
    public MarvinFormat FormatAnalog;
    public int HasFormatDv;
    public MarvinFormat FormatDv;
    public int HasFormatHdv;
    public MarvinFormat FormatHdv;
    public int HasAspect;
    public MarvinAspect Aspect;
    public int HasSplit;
    public int Split;
    public int HasTitle;
    public fixed byte TitleBuf[MarvinLimits.TextMax];
    public int HasKeepRaw;
    public int KeepRaw;
    public uint ControlsSet;    // bit (1 << MarvinControl) per control given
    public int ControlBrightness;
    public int ControlContrast;
    public int ControlSaturation;
    public int ControlHue;
    public int ControlSharpness;
    public int ControlAudioGain;
    // Appended (the core takes the old size too): --deinterlace, --quality, --ffv1-compression.
    public int HasDeinterlace;
    public int Deinterlace;
    public int HasVideoQuality;
    public int VideoQuality;
    public int HasFfv1Compression;
    public int Ffv1Compression;
    // Appended: every control by MarvinControl (those whose ControlsSet bit is set).
    public fixed int Controls[32];
    // Appended: --pcm-audio, --timecode-track.
    public int HasPcmAudio;
    public int PcmAudio;
    public int HasTimecodeTrack;
    public int TimecodeTrack;

    public string Title
    {
        get { fixed (byte* p = TitleBuf) return Utf8Fixed.Get(p, MarvinLimits.TextMax); }
    }

    public int? Control(MarvinControl c)
    {
        if ((ControlsSet & (1u << (int)c)) == 0)
        {
            return null;
        }
        if ((int)c < 32)
        {
            return Controls[(int)c];
        }
        return c switch
        {
            MarvinControl.Brightness => ControlBrightness,
            MarvinControl.Contrast => ControlContrast,
            MarvinControl.Saturation => ControlSaturation,
            MarvinControl.Hue => ControlHue,
            MarvinControl.Sharpness => ControlSharpness,
            MarvinControl.AudioGain => ControlAudioGain,
            _ => null,
        };
    }

    public static MarvinScriptSettings Create()
    {
        var l = new MarvinScriptSettings();
        l.Size = (uint)sizeof(MarvinScriptSettings);
        return l;
    }
}
