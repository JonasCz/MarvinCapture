namespace PinnacleCapture.Interop;

// Every enum in marvin_api.h is a plain C enum, which is `int`-sized under every
// ABI this project targets (MSVC/UCRT64 gcc on Windows). Backing them with
// `int` here keeps struct layout and by-value parameter passing identical to
// the C side.

public enum MarvinStatus : int
{
    Ok = 0,
    ErrAbi,
    ErrArg,
    ErrState,
    ErrNotFound,
    ErrBusy,
    ErrNoDriver,
    ErrUsb,
    ErrFirmware,
    ErrNotReady,
    ErrNoCamera,
    ErrDeck,
    ErrIo,
    ErrExists,
    ErrDiskFull,
    ErrCodec,
    ErrNoMem,
    ErrInternal,
    ErrUnsupported, // not available in this build / on this model (marvin_input_available says why)
    ErrUnplugged,   // the unit was unplugged during the session (state Error; reconnect and reopen)
}

public enum MarvinDevState : int
{
    Ready = 0,
    Preparing,
    InUse,
    OpenHere,
    NoDriver,
    Unsupported,
}

/// <summary>marvin_progress_mode_t: what the taskbar progress should show.</summary>
public enum MarvinProgressMode : int
{
    None = 0,
    Indeterminate,
    Normal,
    Paused,
    Error,
}

public enum MarvinState : int
{
    Closed = 0,
    Preparing,
    Ready,
    Capturing,
    Stopping,
    Rewinding,
    Error,
}

public enum MarvinInput : int
{
    Dv = 0,
    SVideo,
    Composite,
}

public enum MarvinStd : int
{
    Auto = 0,
    Pal,
    Ntsc,
    PalM,
    PalN,
    Pal60,
    Ntsc443,
    NtscJ,
    Secam,
    Count,
}

public enum MarvinControl : int
{
    Brightness = 0,
    Contrast,
    Saturation,
    Hue,
    Sharpness,
    AudioGain,
    // the decoder's further options, in display order (marvin_api.h)
    VideoAgc,
    VideoGain,
    WhitePeak,
    ColourAgc,
    ColourGain,
    ForceColour,
    ColourBandwidth,
    ColourLock,
    CombFilter,
    Reserved2, // unused: was the luma delay (now ChromaDelay); kept so the numbers after it stay
    Prefilter,
    PeakingCentre,
    // which decoder, and the software decoder's options (appended; display order from
    // marvin_decoder_option_list)
    Decoder,
    SwAutoGain,
    Reserved1, // unused: was the line TBC toggle (removed); kept so the numbers after it stay
    SwDelayLine,
    ChromaDelay,
    SwHPosition,
    // both decoders (appended): what an unlocked decoder's frames show (pass / black / repeat)
    Unlocked,
    FieldOrder, // which field starts an analog frame (top / bottom first)
    SwFullFrame, // software decoder: whole frames with the blanking
    Count,
    FirstDecoderOption = VideoAgc,
}

public enum MarvinControlKind : int
{
    Slider = 0,
    Toggle,
    Choice,
}

public enum MarvinDeckState : int
{
    Unknown = 0,
    Stopped,
    Playing,
    Paused,
    FastForward,
    Rewinding,
    Recording,
    NoTape,
}

public enum MarvinDeckCmd : int
{
    Play = 0,
    Pause,
    Stop,
    Ff,
    Rew,
    Eject,  // LOAD MEDIUM eject; only on a deck that has it (status DeckCanEject)
}

/// <summary>marvin_capture_action_t: which capture button a marvin_capture_action_allowed() question is about.</summary>
public enum MarvinCaptureAction : int
{
    StartManual = 0,
    StartAuto,
    Stop,
    StopTape,
}

public enum MarvinFormat : int
{
    AnalogAvi = 0,
    AnalogFfv1Mkv,
    DvRaw,
    DvAvi,
    DvMov,
    HdvTs,
    HdvMov,
    HdvMkv,
    // Appended: lossy, with the system's (normally hardware) encoder; listed by marvin_formats()
    // only where the encoder opened (marvin_encoders_probe).
    AnalogH264Mkv,
    AnalogHevcMkv,
    DvH264Mkv,
    DvHevcMkv,
    HdvTsRepair,    // appended: .m2t with its damaged frames re-encoded; listed behind HdvTs
    Count,
}

/// <summary>marvin_deinterlace_t: the H.264 / HEVC formats' handling of interlaced video.</summary>
public enum MarvinDeinterlace : int
{
    KeepFields = 0,     // each interlaced frame encoded as one progressive picture
    DoubleRate = 1,     // bwdif: every field becomes a frame (25i -> 50p, 29.97i -> 59.94p)
}

/// <summary>marvin_ffv1_compression_t: FFV1's coder settings, all lossless.</summary>
public enum MarvinFfv1Compression : int
{
    Fast = 0,
    Smaller,
    Smallest,
    LevelCount,
}

public enum MarvinKind : int
{
    Analog = 0,
    Dv,
    Hdv,
}

public enum MarvinAspect : int
{
    Auto = 0,
    Aspect4x3,
    Aspect16x9,
}

public enum MarvinEventKind : int
{
    State = 0,
    FileOpened,
    FileClosed,
    Scene,
    Retry,          // the retry of bad sections changed what it does: A = MarvinRetryPhase, Text = status line (was Pass)
    Deck,
    InputFormat,
    Log,
    Error,
    Done,
    Devices,
    CaptureEnded,   // A = MarvinStopReason, Text = ready-made sentence
    Step,           // command-line script: A = step index, Text = its description
    NoVideo,        // a capture that did not end abnormally got no video: A = MarvinStopReason, Text = sentence
    Message,        // command-line script: a line of a step's report (--list-play-modes)
}

/// <summary>What damage makes the capture re-read a section (marvin_retry_on_t).</summary>
public enum MarvinRetryOn : int
{
    AnyDamage = 0,
    Uncorrected = 1,
}

/// <summary>How the capture retries (marvin_retry_mode_api_t).</summary>
public enum MarvinRetryMode : int
{
    Auto = 0,
    EachSection = 1,
    WholeTape = 2,
}

/// <summary>marvin_repair_mode_t: what "DV error repair" / "HDV error repair" does.</summary>
public enum MarvinRepairMode : int
{
    Retry = 0,
    RetrySlow,
    Slow,
    SlowRetry,
    Count,
}

/// <summary>How a retry winds the tape back (marvin_retry_back_t).</summary>
public enum MarvinRetryBack : int
{
    Auto = 0,
    Rewind = 1,
    Search = 2,
}

/// <summary>Where held tape is kept (marvin_retry_storage_t).</summary>
public enum MarvinRetryStorage : int
{
    Auto = 0,   // memory for a short hold, the temporary file for a long one
    File = 1,
    Memory = 2,
}

/// <summary>What the retry of bad sections is doing (marvin_retry_state_t).</summary>
public enum MarvinRetryPhase : int
{
    Idle = 0,
    Holding,
    Rewinding,
    Forwarding,
    Seeking,
    Rereading,
}

/// <summary>Why a capture ended (marvin_stop_reason_t).</summary>
public enum MarvinStopReason : int
{
    None = 0,
    User,
    NoSignal,
    TimeLimit,
    EndOfTape,
    DeviceLost,
    CameraLost,
    DiskFull,
    WriteError,
    Error,
    PipeSlow,       // output to stdout: the reading program could not keep up
    PipeClosed,     // output to stdout: the reading program exited
    DiskSlow,       // the output drive could not keep up; the file ends before the first lost unit
    DecodeSlow,     // analog: the computer could not keep up (software decoder too slow); suggests the hardware decoder
}

public enum MarvinMatrix : int
{
    Bt601 = 0,
    Bt709,
}
