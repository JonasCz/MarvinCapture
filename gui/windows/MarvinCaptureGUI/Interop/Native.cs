using System;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.Marshalling;
using System.Text;

namespace PinnacleCapture.Interop;

/// <summary>
/// Source-generated P/Invoke bindings for every function in
/// src/api/marvin_api.h ("marvin-core", per the Windows app naming in
/// the plan's "Changes after your review"). Raw [LibraryImport] declarations
/// are private/internal; each has a friendlier public wrapper that deals
/// with pinning, SafeHandle, and the fixed-size embedded UTF-8 strings.
///
/// Size-versioned structs the library *fills* are passed by `ref`, never
/// `out`: the header requires the caller to set `size` before the call,
/// and the source generator zero-initialises `out` arguments, which would
/// wipe the size and get every call rejected with MARVIN_ERR_ABI.
/// </summary>
public static unsafe partial class Native
{
    private const string Lib = "marvin-core.dll";

    // ---- basics -----------------------------------------------------

    [LibraryImport(Lib)]
    private static partial uint marvin_api_version();

    [LibraryImport(Lib)]
    private static partial nint marvin_version_string();

    [LibraryImport(Lib)]
    private static partial nint marvin_strerror(MarvinStatus s);

    public static uint ApiVersion() => marvin_api_version();
    public static string VersionString() => PtrToUtf8(marvin_version_string());
    public static string StrError(MarvinStatus s) => PtrToUtf8(marvin_strerror(s));

    [LibraryImport(Lib)]
    private static partial nint marvin_error_text(MarvinStatus s);
    /// <summary>The error as whole sentences for the user, with what to do (StrError is for logs and the command line).</summary>
    public static string ErrorText(MarvinStatus s) => PtrToUtf8(marvin_error_text(s));
    private static string PtrToUtf8(nint p) => p == 0 ? string.Empty : (Marshal.PtrToStringUTF8(p) ?? string.Empty);

    [LibraryImport(Lib)]
    private static partial nint marvin_app_version();

    /// <summary>The application version ("1.0"), the core's VERSION file.</summary>
    public static string AppVersion() => PtrToUtf8(marvin_app_version());

    [LibraryImport(Lib)]
    private static partial nint marvin_app_build_date();

    /// <summary>The day the core was built ("2026-12-23").</summary>
    public static string AppBuildDate() => PtrToUtf8(marvin_app_build_date());

    [LibraryImport(Lib)]
    private static partial nint marvin_app_about();

    /// <summary>What the app is, for the About box (the core's text, the same in every GUI).</summary>
    public static string AppAbout() => PtrToUtf8(marvin_app_about());

    // ---- update check ---------------------------------------------------

    [LibraryImport(Lib)]
    private static partial int marvin_update_refresh(ref MarvinUpdateInfo info, uint timeoutMs);

    [LibraryImport(Lib)]
    private static partial void marvin_format_update(in MarvinUpdateInfo info, byte* out_, nuint cap);

    /// <summary>Blocking (network, at most once a week: otherwise the last result is used), so run it
    /// off the UI thread. True = a newer version is known, <paramref name="info"/> describes it.</summary>
    public static bool UpdateRefresh(out MarvinUpdateInfo info, uint timeoutMs)
    {
        info = MarvinUpdateInfo.Create();
        return marvin_update_refresh(ref info, timeoutMs) != 0 && info.Available != 0;
    }

    /// <summary>"MarvinCapture 1.1 is available (you have 1.0)."</summary>
    public static string FormatUpdate(in MarvinUpdateInfo info)
    {
        const int cap = 256;
        byte* buf = stackalloc byte[cap];
        marvin_format_update(in info, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    // ---- devices ------------------------------------------------------

    // marvin_enumerate() is not used here: it talks to the devices (USB, a GUID probe), which the
    // UI thread must not wait for. DevicesList() gives the device watcher's last list instead.

    [LibraryImport(Lib)]
    private static partial int marvin_devices_list(MarvinDeviceInfo[] out_, int max);

    /// <summary>
    /// The device list for the UI thread: the last one the core's device watcher made, without
    /// waiting for USB (marvin_devices_list). null while the first list is still being made; the
    /// device watch (<see cref="DevicesWait"/>) then reports it.
    /// </summary>
    public static MarvinDeviceInfo[]? DevicesList(int max = 16)
    {
        var buf = new MarvinDeviceInfo[max];
        for (int i = 0; i < max; i++)
        {
            buf[i] = MarvinDeviceInfo.Create();
        }
        int count = marvin_devices_list(buf, max);
        if (count < 0)
        {
            return null;
        }
        int n = Math.Min(count, max);
        if (n == buf.Length)
        {
            return buf;
        }
        var trimmed = new MarvinDeviceInfo[n];
        Array.Copy(buf, trimmed, n);
        return trimmed;
    }

    [LibraryImport(Lib)]
    private static partial nint marvin_devices_list_text(int count);

    /// <summary>The short status while no device is open: "Looking for devices…" (-1), "No device connected" (0), "No device open".</summary>
    public static string DevicesListText(int count) => PtrToUtf8(marvin_devices_list_text(count));

    [LibraryImport(Lib)]
    private static partial nint marvin_usb_hub_hint();

    /// <summary>The core's advice for a device behind a USB hub (platform tool included).</summary>
    public static string UsbHubHint() => PtrToUtf8(marvin_usb_hub_hint());

    [LibraryImport(Lib)]
    private static partial int marvin_perf_check();

    [LibraryImport(Lib)]
    private static partial nint marvin_perf_text(int kind);

    /// <summary>MARVIN_PERF_POWER_PLAN: the Windows power plan is Power saver or Balanced.</summary>
    public const int PerfPowerPlan = 0x2;

    /// <summary>Bitmask of the core's host performance recommendations that apply now (MARVIN_PERF_*).</summary>
    public static int PerfCheck() => marvin_perf_check();

    /// <summary>The core's message for one MARVIN_PERF_* bit.</summary>
    public static string PerfText(int kind) => PtrToUtf8(marvin_perf_text(kind));

    [LibraryImport(Lib)]
    private static partial int marvin_devices_wait(int timeoutMs);

    [LibraryImport(Lib)]
    private static partial void marvin_devices_wake();

    /// <summary>Blocks until devices were plugged/unplugged or another process changed a device's
    /// lock state: 1 = changed, 0 = timeout or woken, &lt;0 = error.</summary>
    public static int DevicesWait(int timeoutMs) => marvin_devices_wait(timeoutMs);

    /// <summary>Makes a pending <see cref="DevicesWait"/> return immediately (shutdown).</summary>
    public static void DevicesWake() => marvin_devices_wake();

    // ---- sessions -------------------------------------------------------

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial MarvinStatus marvin_open(string deviceId, out nint outSession);

    [LibraryImport(Lib, EntryPoint = "marvin_close_async")]
    internal static partial void marvin_close_async_raw(nint s);

    [LibraryImport(Lib)]
    private static partial int marvin_close_wait(int timeoutMs);

    /// <summary>Waits for the sessions still being closed (marvin_close_async); returns how many are left.</summary>
    public static int CloseWait(int timeoutMs) => marvin_close_wait(timeoutMs);

    public static MarvinStatus Open(string deviceId, out MarvinSessionHandle? session)
    {
        var status = marvin_open(deviceId, out nint raw);
        session = (status == MarvinStatus.Ok && raw != 0) ? new MarvinSessionHandle(raw, true) : null;
        return status;
    }

    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_set_input(SafeHandle s, MarvinInput input);
    public static MarvinStatus SetInput(SafeHandle s, MarvinInput input) => marvin_set_input(s, input);

    [LibraryImport(Lib)]
    private static partial int marvin_input_available(MarvinInput input, byte* why, nuint whyCap);

    [LibraryImport(Lib)]
    private static partial int marvin_capture_image_available(int image, byte* why, nuint whyCap);

    /// <summary>
    /// Whether the core offers the analog capture image on this platform (marvin_capture_image_available;
    /// 0 = acap, 1 = araw, the software decoder's): the decoder choice is shown only when araw is.
    /// </summary>
    public static bool CaptureImageAvailable(int image)
    {
        const int cap = 256;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        try
        {
            return marvin_capture_image_available(image, buf, (nuint)cap) != 0;
        }
        catch (EntryPointNotFoundException)
        {
            return image == 0;
        }
    }

    /// <summary>
    /// Whether this build can bring up the input at all (marvin_input_available): DV always; the analog
    /// inputs when the core has its analog source (our acap / araw images). why = the reason for the
    /// user when not.
    /// </summary>
    public static bool InputAvailable(MarvinInput input, out string why)
    {
        const int cap = 256;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        int ok;
        try
        {
            ok = marvin_input_available(input, buf, (nuint)cap);
        }
        catch (EntryPointNotFoundException)
        {
            why = string.Empty;
            return true; // an older core without the call: every input exists
        }
        why = Utf8Fixed.Get(buf, cap);
        return ok != 0;
    }

    // ---- analog controls ------------------------------------------------

    [LibraryImport(Lib)]
    private static partial nint marvin_std_name(MarvinStd std);
    public static string StdName(MarvinStd std) => PtrToUtf8(marvin_std_name(std));

    [LibraryImport(Lib)]
    private static partial int marvin_std_list(MarvinStd* out_, int cap);
    /// <summary>The standards a GUI offers, in display order (Auto first).</summary>
    public static MarvinStd[] StdList()
    {
        const int cap = (int)MarvinStd.Count;
        MarvinStd* buf = stackalloc MarvinStd[cap];
        int n = marvin_std_list(buf, cap);
        return new System.ReadOnlySpan<MarvinStd>(buf, System.Math.Min(n, cap)).ToArray();
    }

    [LibraryImport(Lib)]
    private static partial int marvin_format_std_item(MarvinStd std, int software, byte* out_, nuint cap);
    /// <summary>A standard's list entry with that decoder chosen; false: grey it out (the text says why).</summary>
    public static bool StdItem(MarvinStd std, bool software, out string text)
    {
        const int cap = 96;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        int ok = marvin_format_std_item(std, software ? 1 : 0, buf, (nuint)cap);
        text = Utf8Fixed.Get(buf, cap);
        return ok != 0;
    }

    [LibraryImport(Lib)]
    private static partial int marvin_format_decoder_item(int decoder, MarvinStd std, byte* out_, nuint cap);
    /// <summary>A decoder's list entry with that standard chosen; false: grey it out (the text says why).</summary>
    public static bool DecoderItem(int decoder, MarvinStd std, out string text)
    {
        const int cap = 96;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        int ok = marvin_format_decoder_item(decoder, std, buf, (nuint)cap);
        text = Utf8Fixed.Get(buf, cap);
        return ok != 0;
    }

    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_set_standard(SafeHandle s, MarvinStd std);
    public static MarvinStatus SetStandard(SafeHandle s, MarvinStd std) => marvin_set_standard(s, std);

    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_get_control(SafeHandle s, MarvinControl c, ref MarvinControlInfo out_);
    public static MarvinStatus GetControl(SafeHandle s, MarvinControl c, out MarvinControlInfo info)
    {
        info = MarvinControlInfo.Create();
        return marvin_get_control(s, c, ref info);
    }

    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_control_defaults(MarvinControl c, ref MarvinControlInfo out_);
    /// <summary>The control's label, range and default without a session.</summary>
    public static MarvinStatus ControlDefaults(MarvinControl c, out MarvinControlInfo info)
    {
        info = MarvinControlInfo.Create();
        return marvin_control_defaults(c, ref info);
    }

    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_set_control(SafeHandle s, MarvinControl c, int value);
    public static MarvinStatus SetControl(SafeHandle s, MarvinControl c, int value) => marvin_set_control(s, c, value);

    [LibraryImport(Lib)]
    private static partial MarvinControlKind marvin_control_kind(MarvinControl c);
    /// <summary>Slider, toggle or choice (no session needed).</summary>
    public static MarvinControlKind ControlKind(MarvinControl c) => marvin_control_kind(c);

    [LibraryImport(Lib)]
    private static unsafe partial int marvin_control_linked(MarvinControl c, int value, MarvinControl* ctl, int* val, int cap);

    /// <summary>The other controls to set when the user changes <paramref name="c"/> (marvin_control_linked).</summary>
    public static unsafe (MarvinControl Control, int Value)[] ControlLinked(MarvinControl c, int value)
    {
        const int Cap = 4;
        MarvinControl* ctl = stackalloc MarvinControl[Cap];
        int* val = stackalloc int[Cap];
        var linked = new (MarvinControl, int)[Math.Min(marvin_control_linked(c, value, ctl, val, Cap), Cap)];
        for (int i = 0; i < linked.Length; i++)
        {
            linked[i] = (ctl[i], val[i]);
        }
        return linked;
    }

    [LibraryImport(Lib)]
    private static partial void marvin_format_control_value(MarvinControl c, int value, byte* out_, nuint cap);
    /// <summary>"+1.5 dB", "-2 px", "Wide (1000 kHz)", "On", or the number.</summary>
    public static string FormatControlValue(MarvinControl c, int value)
    {
        const int cap = 64;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        marvin_format_control_value(c, value, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial nint marvin_control_help(MarvinControl c, int software);
    /// <summary>What the control does, for a tooltip; "" for none.</summary>
    public static string ControlHelp(MarvinControl c, bool software) => PtrToUtf8(marvin_control_help(c, software ? 1 : 0));

    [LibraryImport(Lib)]
    private static partial nint marvin_control_label(MarvinControl c, int software);
    /// <summary>The control's label with the hardware or the software decoder.</summary>
    public static string ControlLabel(MarvinControl c, bool software) => PtrToUtf8(marvin_control_label(c, software ? 1 : 0));

    [LibraryImport(Lib)]
    private static partial void marvin_control_live_text(SafeHandle s, MarvinControl c, byte* out_, nuint cap);
    /// <summary>Current measurements for the control's tooltip; "" for none.</summary>
    public static string ControlLiveText(SafeHandle s, MarvinControl c)
    {
        const int cap = 160;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        marvin_control_live_text(s, c, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial int marvin_decoder_option_list(int software, MarvinControl* out_, int cap);
    /// <summary>The Additional options in display order for the hardware or the software decoder:
    /// <see cref="MarvinControl.Decoder"/> first, then that decoder's options.</summary>
    public static MarvinControl[] DecoderOptionList(bool software)
    {
        const int cap = (int)MarvinControl.Count;
        MarvinControl* buf = stackalloc MarvinControl[cap];
        int n = marvin_decoder_option_list(software ? 1 : 0, buf, cap);
        var list = new MarvinControl[System.Math.Min(n, cap)];
        for (int i = 0; i < list.Length; i++)
        {
            list[i] = buf[i];
        }
        return list;
    }

    [LibraryImport(Lib)]
    private static partial nint marvin_control_group(MarvinControl c, int software);
    /// <summary>The header of the group the option starts in that list, else "".</summary>
    public static string ControlGroup(MarvinControl c, bool software) => PtrToUtf8(marvin_control_group(c, software ? 1 : 0));

    [LibraryImport(Lib)]
    private static partial nint marvin_control_note(MarvinControl c);
    /// <summary>A note shown under the control itself, else "".</summary>
    public static string ControlNote(MarvinControl c) => PtrToUtf8(marvin_control_note(c));

    [LibraryImport(Lib)]
    private static partial nint marvin_control_disabled_text(MarvinControl c);
    /// <summary>Why the control may be greyed out, shown under it while it is; "" for none.</summary>
    public static string ControlDisabledText(MarvinControl c) => PtrToUtf8(marvin_control_disabled_text(c));

    // ---- deck -------------------------------------------------------------

    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_deck(SafeHandle s, MarvinDeckCmd cmd);
    public static MarvinStatus Deck(SafeHandle s, MarvinDeckCmd cmd) => marvin_deck(s, cmd);

    // the playback speed menu: items, labels and separators are the core's
    [LibraryImport(Lib)]
    private static partial int marvin_deck_speed_count();
    public static int DeckSpeedCount() => marvin_deck_speed_count();

    [LibraryImport(Lib)]
    private static partial nint marvin_deck_speed_label(int i);
    public static string DeckSpeedLabel(int i) => PtrToUtf8(marvin_deck_speed_label(i));

    [LibraryImport(Lib)]
    private static partial void marvin_format_deck_speed_label(in MarvinStatusSnapshot st, int i, byte* out_, nuint cap);
    /// <summary>The same with what is known of the connected deck: "Slow play 1 (fastest, 0.5x)".</summary>
    public static string FormatDeckSpeedLabel(in MarvinStatusSnapshot st, int i)
    {
        const int cap = 64;
        byte* buf = stackalloc byte[cap];
        marvin_format_deck_speed_label(in st, i, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial int marvin_deck_speed_starts_group(int i);
    public static bool DeckSpeedStartsGroup(int i) => marvin_deck_speed_starts_group(i) != 0;

    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_deck_speed(SafeHandle s, int i);
    public static MarvinStatus DeckSpeed(SafeHandle s, int i) => marvin_deck_speed(s, i);

    // ---- formats ------------------------------------------------------------

    [LibraryImport(Lib)]
    private static partial int marvin_formats(MarvinKind kind, MarvinFormatInfo[] out_, int max);

    public static MarvinFormatInfo[] Formats(MarvinKind kind, int max = 16)
    {
        var buf = new MarvinFormatInfo[max];
        for (int i = 0; i < max; i++)
        {
            buf[i] = MarvinFormatInfo.Create();
        }
        int count = marvin_formats(kind, buf, max);
        int n = Math.Min(count, max);
        if (n == buf.Length)
        {
            return buf;
        }
        var trimmed = new MarvinFormatInfo[n];
        Array.Copy(buf, trimmed, n);
        return trimmed;
    }

    [LibraryImport(Lib)]
    private static partial int marvin_encoders_probe();

    /// <summary>
    /// Opens each H.264 / HEVC encoder once (blocking, typically 50-300 ms each; cached) and returns
    /// the MARVIN_ENC_* mask of those that opened. Run it on a worker thread at startup: the first
    /// <see cref="Formats"/> call of the analog or DV kind otherwise runs it on its caller's thread.
    /// </summary>
    public static int EncodersProbe()
    {
        try
        {
            return marvin_encoders_probe();
        }
        catch (EntryPointNotFoundException)
        {
            return 0; // older core: no such formats
        }
    }

    [LibraryImport(Lib)]
    private static partial void marvin_format_warning(MarvinFormat f, byte* out_, nuint cap);

    /// <summary>The paragraph to show when format f is picked (the H.264 / HEVC formats are lossy), or "".</summary>
    public static string FormatWarning(MarvinFormat f)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        try
        {
            marvin_format_warning(f, buf, (nuint)cap);
        }
        catch (EntryPointNotFoundException)
        {
            return string.Empty;
        }
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void marvin_format_title_help(MarvinInput input, MarvinFormat format, MarvinFormat formatHdv,
                                                         byte* out_, nuint cap);

    /// <summary>
    /// Help text of a "name and title" field, naming the selected formats that store the title and
    /// those that have none. input Dv: the DV input's field (format = the DV format, formatHdv = the
    /// HDV format); an analog input: the analog field (formatHdv is ignored). MarvinFormat.Count for a
    /// list that is still empty.
    /// </summary>
    public static string FormatTitleHelp(MarvinInput input, MarvinFormat format, MarvinFormat formatHdv)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        try
        {
            marvin_format_title_help(input, format, formatHdv, buf, (nuint)cap);
        }
        catch (EntryPointNotFoundException)
        {
            return string.Empty;
        }
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void marvin_format_aspect_help(MarvinFormat f, byte* out_, nuint cap);

    /// <summary>Help text of format f's aspect drop-down: what it does, or (a format that stores no
    /// aspect, MarvinFormatInfo.SupportsAspect 0) why it is disabled and which formats store one.</summary>
    public static string FormatAspectHelp(MarvinFormat f)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        try
        {
            marvin_format_aspect_help(f, buf, (nuint)cap);
        }
        catch (EntryPointNotFoundException)
        {
            return string.Empty;
        }
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void marvin_format_kind_help(MarvinKind kind, byte* out_, nuint cap);

    /// <summary>Tooltip of a kind's format drop-down (AVI / MOV need a clean finish; HDV: MOV / MKV are not truly lossless), or "".</summary>
    public static string FormatKindHelp(MarvinKind kind)
    {
        const int cap = 1024;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        try
        {
            marvin_format_kind_help(kind, buf, (nuint)cap);
        }
        catch (EntryPointNotFoundException)
        {
            return string.Empty;
        }
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void marvin_format_scene_split_help(MarvinFormat f, byte* out_, nuint cap);

    /// <summary>Help text of the "split into scenes" option for format f: what it does, or why it is
    /// always on (MarvinFormatInfo.SceneSplitForced) or not available.</summary>
    public static string FormatSceneSplitHelp(MarvinFormat f)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        try
        {
            marvin_format_scene_split_help(f, buf, (nuint)cap);
        }
        catch (EntryPointNotFoundException)
        {
            return string.Empty;
        }
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_format_options(MarvinFormat f, ref MarvinFormatOptions out_);

    /// <summary>Which format settings apply to f, with the core's labels, ranges and help texts.</summary>
    public static MarvinStatus FormatOptions(MarvinFormat f, out MarvinFormatOptions options)
    {
        options = MarvinFormatOptions.Create();
        try
        {
            return marvin_format_options(f, ref options);
        }
        catch (EntryPointNotFoundException)
        {
            return MarvinStatus.ErrInternal;
        }
    }

    [LibraryImport(Lib)]
    private static partial void marvin_format_quality_hint(MarvinFormat f, int videoQuality, int deinterlace, int is60Hz,
                                                           byte* out_, nuint cap);

    /// <summary>"About 2.9 GB per hour (6.4 Mbit/s)" for one quality setting of an H.264 / HEVC format, else "".</summary>
    public static string FormatQualityHint(MarvinFormat f, int videoQuality, int deinterlace, bool is60Hz)
    {
        const int cap = 128;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        try
        {
            marvin_format_quality_hint(f, videoQuality, deinterlace, is60Hz ? 1 : 0, buf, (nuint)cap);
        }
        catch (EntryPointNotFoundException)
        {
            return string.Empty;
        }
        return Utf8Fixed.Get(buf, cap);
    }

    // ---- capture --------------------------------------------------------------

    [LibraryImport(Lib)]
    private static partial void marvin_capture_opts_defaults(ref MarvinCaptureOpts o);

    [LibraryImport(Lib)]
    private static partial void marvin_retry_setting_range(int which, out int min, out int max, out int def);

    [LibraryImport(Lib)]
    private static partial nint marvin_retry_setting_help(int which);

    /// <summary>Which retry setting: the order marvin_retry_setting_range() / _help() number them.</summary>
    public enum RetrySetting { Attempts = 0, WindowSeconds = 1, PrerollSeconds = 2, Trigger = 3, Checkbox = 4, Mode = 5, Storage = 6, WholeTapeNote = 7, IgnoreStartSeconds = 8, Wind = 9 }

    /// <summary>Range and default of a retry setting (attempts, window, preroll), from the core.</summary>
    public static (int Min, int Max, int Default) RetrySettingRange(RetrySetting which)
    {
        try
        {
            marvin_retry_setting_range((int)which, out int lo, out int hi, out int def);
            return (lo, hi, def);
        }
        catch (EntryPointNotFoundException)
        {
            return which switch
            {
                RetrySetting.Attempts => (1, 10, 3),
                RetrySetting.WindowSeconds => (10, 3600, 0),
                RetrySetting.IgnoreStartSeconds => (0, 600, 5),
                _ => (1, 30, 3),
            };
        }
    }

    // "Attempts per section": items, labels and values (MarvinCaptureOpts.RetryAttempts, and the setting) are the core's.
    [LibraryImport(Lib)]
    private static partial int marvin_retry_attempts_count();
    public static int RetryAttemptsCount() => marvin_retry_attempts_count();

    [LibraryImport(Lib)]
    private static partial nint marvin_retry_attempts_label(int item);
    public static string RetryAttemptsLabel(int item) => PtrToUtf8(marvin_retry_attempts_label(item));

    [LibraryImport(Lib)]
    private static partial int marvin_retry_attempts_value(int item);
    public static int RetryAttemptsValue(int item) => marvin_retry_attempts_value(item);

    /// <summary>The item of a value; the default's for 0 or one there is no item for.</summary>
    [LibraryImport(Lib)]
    private static partial int marvin_retry_attempts_item(int value);
    public static int RetryAttemptsItem(int value) => marvin_retry_attempts_item(value);

    /// <summary>The core's help text (tooltip) of a retry setting or the retry check box.</summary>
    public static string RetrySettingHelp(RetrySetting which)
    {
        try
        {
            return PtrToUtf8(marvin_retry_setting_help((int)which));
        }
        catch (EntryPointNotFoundException)
        {
            return string.Empty;
        }
    }

    public static MarvinCaptureOpts CaptureOptsDefaults()
    {
        var o = MarvinCaptureOpts.Create();
        marvin_capture_opts_defaults(ref o);
        return o;
    }

    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_check_output(SafeHandle s, in MarvinCaptureOpts o, ref MarvinOutputCheck out_);
    public static MarvinStatus CheckOutput(SafeHandle s, in MarvinCaptureOpts o, out MarvinOutputCheck check)
    {
        check = MarvinOutputCheck.Create();
        return marvin_check_output(s, in o, ref check);
    }

    [LibraryImport(Lib)]
    private static partial int marvin_format_output_question(in MarvinOutputCheck c, byte* title, nuint titleCap, byte* text, nuint textCap);
    /// <summary>What to ask before the capture starts (all but a taken name, Collision); null for nothing.</summary>
    public static (string Title, string Text)? OutputQuestion(in MarvinOutputCheck check)
    {
        const int titleCap = 64, textCap = 512;
        byte* title = stackalloc byte[titleCap];
        byte* text = stackalloc byte[textCap];
        return marvin_format_output_question(in check, title, (nuint)titleCap, text, (nuint)textCap) != 0
            ? (Utf8Fixed.Get(title, titleCap), Utf8Fixed.Get(text, textCap)) : null;
    }

    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_capture_start(SafeHandle s, in MarvinCaptureOpts o, int overwrite);
    public static MarvinStatus CaptureStart(SafeHandle s, in MarvinCaptureOpts o, bool overwrite) =>
        marvin_capture_start(s, in o, overwrite ? 1 : 0);

    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_set_output_hint(SafeHandle s, in MarvinCaptureOpts o);

    /// <summary>
    /// Tells the core where the next capture would go (path + formats) so the
    /// status snapshot can report free space / time left before capturing.
    /// Added to the API by the engine workstream; an older core without the
    /// export just reports ErrInternal here instead of throwing.
    /// </summary>
    public static MarvinStatus SetOutputHint(SafeHandle s, in MarvinCaptureOpts o)
    {
        try
        {
            return marvin_set_output_hint(s, in o);
        }
        catch (EntryPointNotFoundException)
        {
            return MarvinStatus.ErrInternal;
        }
    }

    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_reset_counters(SafeHandle s);

    /// <summary>Zeroes the frame counters; only while READY with no video coming in, else ErrState.</summary>
    public static MarvinStatus ResetCounters(SafeHandle s) => marvin_reset_counters(s);

    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_reset_deck_learned(SafeHandle s);

    /// <summary>Forgets what was learned about how the connected deck winds; only while the status says so, else ErrState.</summary>
    public static MarvinStatus ResetDeckLearned(SafeHandle s) => marvin_reset_deck_learned(s);

    [LibraryImport(Lib)]
    private static partial nint marvin_counters_reset_hint(MarvinState state, int signal);

    /// <summary>"Click to reset the counters" while <see cref="ResetCounters"/> is allowed, else "".</summary>
    public static string CountersResetHint(MarvinState state, bool signal) =>
        PtrToUtf8(marvin_counters_reset_hint(state, signal ? 1 : 0));

    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_capture_stop(SafeHandle s);
    public static MarvinStatus CaptureStop(SafeHandle s) => marvin_capture_stop(s);

    /// <summary>stopDeck: 1 = never send deck Stop, 2 = always (see MARVIN_STOP_DECK_*).</summary>
    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_capture_stop_ex(SafeHandle s, int stopDeck);
    public static MarvinStatus CaptureStop(SafeHandle s, bool stopDeck) => marvin_capture_stop_ex(s, stopDeck ? 2 : 1);

    /// <summary>Stops the way the capture was started: deck Stop only if it was started with the deck (MARVIN_STOP_DECK_AS_STARTED).</summary>
    public static MarvinStatus CaptureStopAsStarted(SafeHandle s) => marvin_capture_stop_ex(s, 0);

    // ---- status -----------------------------------------------------------------

    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_get_status(SafeHandle s, ref MarvinStatusSnapshot out_);
    public static MarvinStatus GetStatus(SafeHandle s, out MarvinStatusSnapshot status)
    {
        status = MarvinStatusSnapshot.Create();
        return marvin_get_status(s, ref status);
    }

    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_get_capture_end_status(SafeHandle s, ref MarvinStatusSnapshot out_);

    [LibraryImport(Lib)]
    private static partial void marvin_format_capture_notification(in MarvinStatusSnapshot st, byte* title, nuint titleCap,
                                                                   byte* body, nuint bodyCap);

    /// <summary>The notification for the capture that ended last in this session; null if none has.
    /// SavedFile: the last file it saved, "" for none.</summary>
    public static (string Title, string Body, string SavedFile)? CaptureEndNotification(SafeHandle s)
    {
        var st = MarvinStatusSnapshot.Create();
        if (marvin_get_capture_end_status(s, ref st) != MarvinStatus.Ok)
        {
            return null;
        }
        const int titleCap = 320, bodyCap = 512;
        byte* title = stackalloc byte[titleCap];
        byte* body = stackalloc byte[bodyCap];
        marvin_format_capture_notification(in st, title, (nuint)titleCap, body, (nuint)bodyCap);
        return (Utf8Fixed.Get(title, titleCap), Utf8Fixed.Get(body, bodyCap), st.SavedFile);
    }

    [LibraryImport(Lib)]
    private static partial void marvin_format_status_line(in MarvinStatusSnapshot st, byte* out_, nuint cap);

    public static string FormatStatusLine(in MarvinStatusSnapshot st)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        marvin_format_status_line(in st, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial int marvin_stop_reason_abnormal(MarvinStopReason reason);

    /// <summary>The core's rule: a capture that ended this way failed or lost something (dialog), else it ended normally (status bar).</summary>
    public static bool StopReasonAbnormal(MarvinStopReason reason) => marvin_stop_reason_abnormal(reason) != 0;

    [LibraryImport(Lib)]
    private static partial int marvin_format_stop_countdown(in MarvinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>"Stopping capture in 1m30s" while the no-signal countdown runs, else "".</summary>
    public static string FormatStopCountdown(in MarvinStatusSnapshot st)
    {
        const int cap = 96;
        byte* buf = stackalloc byte[cap];
        return marvin_format_stop_countdown(in st, buf, (nuint)cap) != 0 ? Utf8Fixed.Get(buf, cap) : "";
    }

    [LibraryImport(Lib)]
    private static partial int marvin_format_stop_line(in MarvinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>The line under the stop button: "Stopping in 12m30s", or "".</summary>
    public static string FormatStopLine(in MarvinStatusSnapshot st)
    {
        const int cap = 96;
        byte* buf = stackalloc byte[cap];
        return marvin_format_stop_line(in st, buf, (nuint)cap) != 0 ? Utf8Fixed.Get(buf, cap) : "";
    }

    [LibraryImport(Lib)]
    private static partial MarvinProgressMode marvin_status_progress(in MarvinStatusSnapshot st, double idleTotalS,
                                                                     double durationTotalS, ref double fraction);

    /// <summary>Taskbar progress mode and fraction (0..1) for a status snapshot, decided by the core.</summary>
    public static MarvinProgressMode StatusProgress(in MarvinStatusSnapshot st, double idleTotalS, double durationTotalS,
                                                    out double fraction)
    {
        fraction = 0;
        return marvin_status_progress(in st, idleTotalS, durationTotalS, ref fraction);
    }

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial void marvin_format_window_title(in MarvinStatusSnapshot st, string? deviceName, byte* out_, nuint cap);

    /// <summary>The window title; deviceName null when no unit is selected.</summary>
    public static string FormatWindowTitle(in MarvinStatusSnapshot st, string? deviceName)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        marvin_format_window_title(in st, deviceName, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    // ---- ready-made texts and enable rules ----------------------------------------

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial uint marvin_next_file_number(string path);

    /// <summary>marvin_capture_opts_t.first_number for a capture to this path: one past the highest "name-NNNN.ext" in its directory.</summary>
    public static uint NextFileNumber(string path) => marvin_next_file_number(path);

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial int marvin_validate_output_name(string name, byte* reason, nuint cap);

    /// <summary>The core's check of a typed file name (no folder, no drive); null if usable, else the reason to show.</summary>
    public static string? ValidateOutputName(string name)
    {
        const int cap = 256;
        byte* buf = stackalloc byte[cap];
        return marvin_validate_output_name(name, buf, (nuint)cap) != 0 ? null : Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial int marvin_check_text_lengths(string path, string? title, byte* reason, nuint cap);

    /// <summary>The core's check that the path and title fit the fixed option fields (they cut silently); null if they fit, else the reason to show. Call with the strings, not with a filled MarvinCaptureOpts.</summary>
    public static string? CheckTextLengths(string path, string? title)
    {
        const int cap = 256;
        byte* buf = stackalloc byte[cap];
        return marvin_check_text_lengths(path, title, buf, (nuint)cap) != 0 ? null : Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial void marvin_format_deck_state(MarvinDeckState s, string? camera, byte* out_, nuint cap);

    /// <summary>"Sony DCR-TRV900 — Stopped"; the state alone without a camera name.</summary>
    public static string FormatDeckState(MarvinDeckState s, string? cameraName)
    {
        const int cap = 160;
        byte* buf = stackalloc byte[cap];
        marvin_format_deck_state(s, cameraName, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void marvin_format_deck_tip(MarvinDeckState s, int busy, byte* out_, nuint cap);

    /// <summary>"Deck: Playing", or "Deck: Playing\nWaiting for the deck to respond" while a command is pending.</summary>
    public static string FormatDeckTip(MarvinDeckState s, bool busy)
    {
        const int cap = 96;
        byte* buf = stackalloc byte[cap];
        marvin_format_deck_tip(s, busy ? 1 : 0, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial int marvin_format_deck_learned(in MarvinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>The deck tooltip's lines about how the deck winds, "" for none; resettable: a click may forget them.</summary>
    public static string FormatDeckLearned(in MarvinStatusSnapshot st, out bool resettable)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        resettable = marvin_format_deck_learned(in st, buf, (nuint)cap) != 0;
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial int marvin_deck_eject_button(MarvinState state, int deckAvailable, MarvinDeckState deck, int canEject, out int enabled);

    /// <summary>The Eject button (core rule): returns whether it is shown (a deck that can eject), enabled whether it can be pressed.</summary>
    public static bool DeckEjectButton(MarvinState state, bool deckAvailable, MarvinDeckState deck, int canEject, out bool enabled)
    {
        bool shown = marvin_deck_eject_button(state, deckAvailable ? 1 : 0, deck, canEject, out int en) != 0;
        enabled = en != 0;
        return shown;
    }

    [LibraryImport(Lib)]
    private static partial int marvin_deck_speed_button(MarvinState state, int deckAvailable, MarvinDeckState deck);

    /// <summary>Whether the playback speed button is enabled (core rule).</summary>
    public static bool DeckSpeedButton(MarvinState state, bool deckAvailable, MarvinDeckState deck) =>
        marvin_deck_speed_button(state, deckAvailable ? 1 : 0, deck) != 0;

    [LibraryImport(Lib)]
    private static partial int marvin_deck_speed_allowed(MarvinState state, int deckAvailable, MarvinDeckState deck, uint missing, int i);

    /// <summary>Whether item i of the playback speed menu is enabled (core rule; missing = the status' DeckSpeedMissing).</summary>
    public static bool DeckSpeedAllowed(MarvinState state, bool deckAvailable, MarvinDeckState deck, uint missing, int i) =>
        marvin_deck_speed_allowed(state, deckAvailable ? 1 : 0, deck, missing, i) != 0;

    [LibraryImport(Lib)]
    private static partial int marvin_deck_cmd_allowed(MarvinState state, int deckAvailable, MarvinDeckState deck, MarvinDeckCmd cmd);

    /// <summary>Whether the deck button for cmd is enabled (core rule; deckAvailable = a camera is on the bus).</summary>
    public static bool DeckCmdAllowed(MarvinState state, bool deckAvailable, MarvinDeckState deck, MarvinDeckCmd cmd) =>
        marvin_deck_cmd_allowed(state, deckAvailable ? 1 : 0, deck, cmd) != 0;

    [LibraryImport(Lib)]
    private static partial int marvin_capture_action_allowed(MarvinState state, int deckAvailable, MarvinCaptureAction action);

    /// <summary>Whether the capture button for this action is enabled (core rule).</summary>
    public static bool CaptureActionAllowed(MarvinState state, bool deckAvailable, MarvinCaptureAction action) =>
        marvin_capture_action_allowed(state, deckAvailable ? 1 : 0, action) != 0;

    [LibraryImport(Lib)]
    private static partial nint marvin_capture_action_help(MarvinCaptureAction action);
    /// <summary>Tooltip of a DV/HDV capture button.</summary>
    public static string CaptureActionHelp(MarvinCaptureAction action) => PtrToUtf8(marvin_capture_action_help(action));

    [LibraryImport(Lib)]
    private static partial int marvin_manual_capture_allowed(MarvinState state, int deckAvailable, MarvinDeckState deck, int signal);

    /// <summary>DV/HDV "Manual capture" start is enabled (core rule: READY, and video already arriving or a camera with the deck playing).</summary>
    public static bool ManualCaptureAllowed(MarvinState state, bool deckAvailable, MarvinDeckState deck, bool signal) =>
        marvin_manual_capture_allowed(state, deckAvailable ? 1 : 0, deck, signal ? 1 : 0) != 0;

    [LibraryImport(Lib)]
    private static partial nint marvin_manual_capture_block_text(int deckAvailable, MarvinDeckState deck, int signal);

    /// <summary>Why the deck blocks Manual capture ("Start playback on the tape first"), "" when it does not (or video is already arriving).</summary>
    public static string ManualCaptureBlockText(bool deckAvailable, MarvinDeckState deck, bool signal) =>
        PtrToUtf8(marvin_manual_capture_block_text(deckAvailable ? 1 : 0, deck, signal ? 1 : 0));

    [LibraryImport(Lib)]
    private static partial int marvin_state_is_capturing(MarvinState state);

    /// <summary>Capturing, Stopping or Rewinding: a capture is running or ending.</summary>
    public static bool StateIsCapturing(MarvinState state) => marvin_state_is_capturing(state) != 0;

    [LibraryImport(Lib)]
    private static partial void marvin_format_state(in MarvinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>"Ready", "Rewinding to the start", ...</summary>
    public static string FormatState(in MarvinStatusSnapshot st)
    {
        const int cap = 64;
        byte* buf = stackalloc byte[cap];
        marvin_format_state(in st, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial int marvin_format_status_short(in MarvinStatusSnapshot st, int behindHub, byte* out_, nuint cap);

    /// <summary>The status bar's first line. <paramref name="hubReady"/>: it is the "Ready (connection via USB hub ...)" text, whose tooltip is the hub hint.</summary>
    public static string FormatStatusShort(in MarvinStatusSnapshot st, bool behindHub, out bool hubReady)
    {
        const int cap = MarvinLimits.PathMax + MarvinLimits.TextMax; // a long file name, then "  ·  " and the retry
        byte* buf = stackalloc byte[cap];
        hubReady = marvin_format_status_short(in st, behindHub ? 1 : 0, buf, (nuint)cap) != 0;
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void marvin_format_signal(in MarvinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>"DV · SP · PAL", "HDV · 1080i25", "S-Video · NTSC", ...</summary>
    public static string FormatSignal(in MarvinStatusSnapshot st)
    {
        const int cap = 96;
        byte* buf = stackalloc byte[cap];
        marvin_format_signal(in st, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial int marvin_preview_message(in MarvinStatusSnapshot st, int hasPicture, int shown, byte* out_, nuint cap);

    /// <summary>Whether the message box over the preview shows, and its text (marvin_preview_message: the core
    /// decides, with the box's last state so it does not flash during a device or input switch).
    /// failed: there is no picture because drawing it fails.</summary>
    public static bool PreviewMessage(in MarvinStatusSnapshot st, bool hasPicture, bool failed, bool shown, out string text)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        bool show = marvin_preview_message(in st, hasPicture ? 1 : failed ? -1 : 0, shown ? 1 : 0, buf, (nuint)cap) != 0;
        text = Utf8Fixed.Get(buf, cap);
        return show;
    }

    [LibraryImport(Lib)]
    private static partial int marvin_preview_capture_info(in MarvinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>The last capture's counts below that box's text; "" when there is nothing to show.</summary>
    public static string PreviewCaptureInfo(in MarvinStatusSnapshot st)
    {
        const int cap = 2048;   // MARVIN_FRAMES_DETAIL_MAX
        byte* buf = stackalloc byte[cap];
        return marvin_preview_capture_info(in st, buf, (nuint)cap) != 0 ? Utf8Fixed.Get(buf, cap) : "";
    }

    [LibraryImport(Lib)]
    private static partial int marvin_format_saved_file(in MarvinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>"Saved tape-0001.avi" after a capture, "" when there is no saved file.</summary>
    public static string FormatSavedFile(in MarvinStatusSnapshot st)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        return marvin_format_saved_file(in st, buf, (nuint)cap) != 0 ? Utf8Fixed.Get(buf, cap) : "";
    }

    [LibraryImport(Lib)]
    private static partial void marvin_format_signal_tip(in MarvinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>"Receiving DV · PAL", "No signal from the camera or deck".</summary>
    public static string FormatSignalTip(in MarvinStatusSnapshot st)
    {
        const int cap = 160;
        byte* buf = stackalloc byte[cap];
        marvin_format_signal_tip(in st, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void marvin_format_frames(in MarvinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>"1.2k · 2 err · 0 missed".</summary>
    public static string FormatFrames(in MarvinStatusSnapshot st)
    {
        const int cap = 160;
        byte* buf = stackalloc byte[cap];
        marvin_format_frames(in st, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void marvin_format_frames_detail(in MarvinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>The frames item's multi-line tooltip.</summary>
    public static string FormatFramesDetail(in MarvinStatusSnapshot st)
    {
        const int cap = 2048;   // MARVIN_FRAMES_DETAIL_MAX
        byte* buf = stackalloc byte[cap];
        marvin_format_frames_detail(in st, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void marvin_format_sizes(in MarvinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>"1.5 GB (300.0 MB this file)": this capture and the current file.</summary>
    public static string FormatSizes(in MarvinStatusSnapshot st)
    {
        const int cap = 96;
        byte* buf = stackalloc byte[cap];
        marvin_format_sizes(in st, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void marvin_format_storage_free(in MarvinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>"· 20.0 GB free · 95 min left" (either part only when known), else "".</summary>
    public static string FormatStorageFree(in MarvinStatusSnapshot st)
    {
        const int cap = 160;
        byte* buf = stackalloc byte[cap];
        marvin_format_storage_free(in st, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void marvin_format_storage_detail(in MarvinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>The storage item's multi-line tooltip.</summary>
    public static string FormatStorageDetail(in MarvinStatusSnapshot st)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        marvin_format_storage_detail(in st, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void marvin_device_display_name(in MarvinDeviceInfo d, byte* out_, nuint cap);

    /// <summary>The device's name as device lists show it.</summary>
    public static string DeviceDisplayName(in MarvinDeviceInfo d)
    {
        const int cap = 160;
        byte* buf = stackalloc byte[cap];
        marvin_device_display_name(in d, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void marvin_device_status_text(in MarvinDeviceInfo d, int capturingHere, byte* out_, nuint cap);

    /// <summary>The device badge: "Capturing", "Ready", "In use", ...</summary>
    public static string DeviceStatusText(in MarvinDeviceInfo d, bool capturingHere)
    {
        const int cap = 64;
        byte* buf = stackalloc byte[cap];
        marvin_device_status_text(in d, capturingHere ? 1 : 0, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial int marvin_device_unavailable_reason(in MarvinDeviceInfo d, byte* out_, nuint cap);

    /// <summary>Why the device can't be picked (tooltip), or null when it can.</summary>
    public static string? DeviceUnavailableReason(in MarvinDeviceInfo d)
    {
        const int cap = 256;
        byte* buf = stackalloc byte[cap];
        return marvin_device_unavailable_reason(in d, buf, (nuint)cap) != 0 ? Utf8Fixed.Get(buf, cap) : null;
    }

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial int marvin_device_pick_initial(MarvinDeviceInfo* devs, int n, string? wanted, string? remembered,
                                                          byte* note, nuint cap);

    /// <summary>
    /// The device to open while none is open (marvin_device_pick_initial): --device, else the one used last
    /// time, else the first usable one. Index into <paramref name="devs"/> or -1; <paramref name="note"/> is
    /// the core's sentence when that is not the device asked for / used last time, else "".
    /// </summary>
    public static int DevicePickInitial(MarvinDeviceInfo[] devs, string? wanted, string? remembered, out string note)
    {
        const int cap = 1024;
        byte* buf = stackalloc byte[cap];
        int i;
        fixed (MarvinDeviceInfo* p = devs)
        {
            i = marvin_device_pick_initial(p, devs.Length, wanted, remembered, buf, (nuint)cap);
        }
        note = Utf8Fixed.Get(buf, cap);
        return i;
    }

    [LibraryImport(Lib)]
    private static partial void marvin_device_remember_value(in MarvinDeviceInfo d, byte* out_, nuint cap);

    /// <summary>What to store as gui.last_device for this device ("" = store nothing; marvin_device_remember_value).</summary>
    public static string DeviceRememberValue(in MarvinDeviceInfo d)
    {
        const int cap = 128;
        byte* buf = stackalloc byte[cap];
        marvin_device_remember_value(in d, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    // ---- recent devices (marvin_device_recent*) ---------------------------------------

    [LibraryImport(Lib)]
    private static partial void marvin_device_recent_add(in MarvinDeviceInfo d);

    /// <summary>Puts an opened device first in the core's list of recent devices.</summary>
    public static void DeviceRecentAdd(in MarvinDeviceInfo d) => marvin_device_recent_add(in d);

    [LibraryImport(Lib)]
    private static partial int marvin_device_recent(int index, byte* value, nuint valueCap, byte* text, nuint textCap);

    /// <summary>The recent devices, newest first (value for --device, menu text); empty with fewer than two.</summary>
    public static System.Collections.Generic.List<(string Value, string Text)> DeviceRecents()
    {
        const int valueCap = 128;
        const int textCap = 384;
        byte* value = stackalloc byte[valueCap];
        byte* text = stackalloc byte[textCap];
        var list = new System.Collections.Generic.List<(string Value, string Text)>();
        while (marvin_device_recent(list.Count, value, (nuint)valueCap, text, (nuint)textCap) != 0)
        {
            list.Add((Utf8Fixed.Get(value, valueCap), Utf8Fixed.Get(text, textCap)));
        }
        return list;
    }

    [LibraryImport(Lib)]
    private static partial nint marvin_device_recent_heading();

    public static string DeviceRecentHeading() => PtrToUtf8(marvin_device_recent_heading());

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial uint marvin_device_holder_pid(string want);

    /// <summary>The process that has this device open, 0 if none. Enumerates: waits for USB.</summary>
    public static uint DeviceHolderPid(string want) => marvin_device_holder_pid(want);

    [LibraryImport(Lib)]
    private static partial int marvin_device_open_problem(in MarvinDeviceInfo d, byte* out_, nuint cap);

    /// <summary>The sentence for a failed attempt to open the device, or null when it can be opened.</summary>
    public static string? DeviceOpenProblem(in MarvinDeviceInfo d)
    {
        const int cap = 256;
        byte* buf = stackalloc byte[cap];
        return marvin_device_open_problem(in d, buf, (nuint)cap) != 0 ? Utf8Fixed.Get(buf, cap) : null;
    }

    [LibraryImport(Lib)]
    private static partial nint marvin_no_devices_hint();

    /// <summary>The hint shown while no device is found (platform-specific).</summary>
    public static string NoDevicesHint() => PtrToUtf8(marvin_no_devices_hint());

    // ---- device labels (marvin_device_label*) -----------------------------------------

    /// <summary>MARVIN_DEVICE_LABEL_MAX: the longest label, in characters.</summary>
    public const int DeviceLabelMax = 40;

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial void marvin_device_label(string serial, string id, byte* out_, nuint cap);

    /// <summary>The text after the device's name in lists: its label, else the serial as on the box label (marvin_format_serial), else the id.</summary>
    public static string DeviceLabel(string serial, string id)
    {
        const int cap = 256;
        byte* buf = stackalloc byte[cap];
        marvin_device_label(serial, id, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial void marvin_device_label_default(string serial, string id, byte* out_, nuint cap);

    /// <summary>What the device shows without a label: the serial as on the box label (marvin_format_serial), else the id.</summary>
    public static string DeviceLabelDefault(string serial, string id)
    {
        const int cap = 256;
        byte* buf = stackalloc byte[cap];
        marvin_device_label_default(serial, id, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial MarvinStatus marvin_device_label_set(string serial, string id, string label);

    /// <summary>Stores the device's label (cleaned; "" or the serial removes it).</summary>
    public static MarvinStatus DeviceLabelSet(string serial, string id, string label) => marvin_device_label_set(serial, id, label);

    [LibraryImport(Lib)]
    private static partial nint marvin_device_label_title();
    [LibraryImport(Lib)]
    private static partial nint marvin_device_label_help();

    /// <summary>The relabel dialog's title.</summary>
    public static string DeviceLabelTitle() => PtrToUtf8(marvin_device_label_title());
    /// <summary>The explanation above the relabel field.</summary>
    public static string DeviceLabelHelp() => PtrToUtf8(marvin_device_label_help());

    [LibraryImport(Lib)]
    private static partial nint marvin_device_label_reset_help();

    /// <summary>Tooltip of the button that puts the serial back into the relabel field.</summary>
    public static string DeviceLabelResetHelp() => PtrToUtf8(marvin_device_label_reset_help());

    // ---- events -------------------------------------------------------------------

    [LibraryImport(Lib)]
    private static partial int marvin_poll_event(SafeHandle s, ref MarvinEvent out_);
    public static bool PollEvent(SafeHandle s, out MarvinEvent evt)
    {
        evt = MarvinEvent.Create();
        return marvin_poll_event(s, ref evt) != 0;
    }

    [LibraryImport(Lib, EntryPoint = "marvin_poll_event")]
    private static partial int marvin_poll_event_raw(nint s, ref MarvinEvent out_);

    /// <summary>Process-wide log events (no session open yet): s == NULL is documented as valid.</summary>
    public static bool PollProcessEvent(out MarvinEvent evt)
    {
        evt = MarvinEvent.Create();
        return marvin_poll_event_raw(0, ref evt) != 0;
    }

    [LibraryImport(Lib)]
    private static partial int marvin_format_event(in MarvinEvent e, byte* out_, nuint cap);

    /// <summary>The event as a log line ("Deck: Playing", marvin_format_event), or null if it needs none.</summary>
    public static string? FormatEvent(in MarvinEvent e)
    {
        const int cap = MarvinLimits.PathMax + 128; // MARVIN_EVENT_LINE_MAX
        byte* buf = stackalloc byte[cap];
        return marvin_format_event(in e, buf, (nuint)cap) != 0 ? Utf8Fixed.Get(buf, cap) : null;
    }

    [LibraryImport(Lib)]
    private static partial void marvin_set_log_level(int level);
    public static void SetLogLevel(int level) => marvin_set_log_level(level);

    // ---- diagnostics ----------------------------------------------------------------

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial MarvinStatus marvin_log_file_start(string? dir, string? prefix, byte* pathOut, nuint cap);

    /// <summary>Starts the core's log file in %TEMP% (marvin_log_file_start); its path, or null.</summary>
    public static string? LogFileStart()
    {
        const int cap = 1024;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        return marvin_log_file_start(null, "MarvinCapture", buf, (nuint)cap) == MarvinStatus.Ok ? Utf8Fixed.Get(buf, cap) : null;
    }

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial void marvin_log_file_write(string line);

    /// <summary>A line of ours (not a core log line) for the log file.</summary>
    public static void LogFileWrite(string line) => marvin_log_file_write(line);

    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_log_file_path(byte* outBuf, nuint cap);

    /// <summary>The open log file's path (marvin_log_file_path, backslashes), or null when there is none.</summary>
    public static string? LogFilePath()
    {
        const int cap = 2048;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        return marvin_log_file_path(buf, (nuint)cap) == MarvinStatus.Ok ? Utf8Fixed.Get(buf, cap) : null;
    }

    [LibraryImport(Lib)]
    private static partial void marvin_ui_heartbeat(int alive);

    /// <summary>From the UI thread's status timer: the core logs when the UI thread stops coming back (marvin_ui_heartbeat).</summary>
    public static void UiHeartbeat(bool alive) => marvin_ui_heartbeat(alive ? 1 : 0);

    // ---- preview --------------------------------------------------------------------

    [LibraryImport(Lib)]
    private static partial int marvin_preview_wait(SafeHandle s, ulong afterSeq, int timeoutMs);
    public static int PreviewWait(SafeHandle s, ulong afterSeq, int timeoutMs) => marvin_preview_wait(s, afterSeq, timeoutMs);

    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_preview_lock(SafeHandle s, ref MarvinFrame out_);
    public static MarvinStatus PreviewLock(SafeHandle s, out MarvinFrame frame)
    {
        frame = MarvinFrame.Create();
        return marvin_preview_lock(s, ref frame);
    }

    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_preview_lock_due(SafeHandle s, double now, ref MarvinFrame out_);
    public static MarvinStatus PreviewLockDue(SafeHandle s, double now, out MarvinFrame frame)
    {
        frame = MarvinFrame.Create();
        return marvin_preview_lock_due(s, now, ref frame);
    }

    [LibraryImport(Lib)]
    private static partial int marvin_preview_next_time(SafeHandle s, out double t);
    public static bool PreviewNextTime(SafeHandle s, out double t) => marvin_preview_next_time(s, out t) != 0;

    [LibraryImport(Lib)]
    private static partial double marvin_clock_now();
    public static double ClockNow() => marvin_clock_now();

    [LibraryImport(Lib)]
    private static partial void marvin_preview_unlock(SafeHandle s);
    public static void PreviewUnlock(SafeHandle s) => marvin_preview_unlock(s);

    [LibraryImport(Lib)]
    private static partial void marvin_preview_enable(SafeHandle s, int enabled);
    public static void PreviewEnable(SafeHandle s, bool enabled) => marvin_preview_enable(s, enabled ? 1 : 0);

    [LibraryImport(Lib)]
    private static partial void marvin_set_aspect(SafeHandle s, MarvinAspect aspect);
    public static void SetAspect(SafeHandle s, MarvinAspect aspect) => marvin_set_aspect(s, aspect);

    // The error repair modes and the speeds for slow play: items, texts and rules are the core's (marvin_repair_*, marvin_slow_speed_*).
    [LibraryImport(Lib)]
    private static partial nint marvin_repair_mode_label(int mode);
    public static string RepairModeLabel(MarvinRepairMode mode) => PtrToUtf8(marvin_repair_mode_label((int)mode));

    [LibraryImport(Lib)]
    private static partial nint marvin_repair_mode_text(MarvinKind kind, int mode);
    public static string RepairModeText(MarvinKind kind, MarvinRepairMode mode) => PtrToUtf8(marvin_repair_mode_text(kind, (int)mode));

    [LibraryImport(Lib)]
    private static partial nint marvin_repair_mode_note(MarvinKind kind, int deckSlowPlay);
    /// <summary>Why only one mode can be chosen (HDV, a deck without slow play), else "".</summary>
    public static string RepairModeNote(MarvinKind kind, int deckSlowPlay) => PtrToUtf8(marvin_repair_mode_note(kind, deckSlowPlay));

    [LibraryImport(Lib)]
    private static partial int marvin_repair_mode_allowed(MarvinKind kind, int mode, int deckSlowPlay);
    public static bool RepairModeAllowed(MarvinKind kind, MarvinRepairMode mode, int deckSlowPlay) => marvin_repair_mode_allowed(kind, (int)mode, deckSlowPlay) != 0;

    [LibraryImport(Lib)]
    private static partial int marvin_repair_mode_effective(MarvinKind kind, int mode, int deckSlowPlay);
    /// <summary>The mode in effect for the one chosen.</summary>
    public static MarvinRepairMode RepairModeEffective(MarvinKind kind, MarvinRepairMode mode, int deckSlowPlay) =>
        (MarvinRepairMode)marvin_repair_mode_effective(kind, (int)mode, deckSlowPlay);

    [LibraryImport(Lib)]
    private static partial int marvin_repair_mode_retries(int mode);
    public static bool RepairModeRetries(MarvinRepairMode mode) => marvin_repair_mode_retries((int)mode) != 0;

    [LibraryImport(Lib)]
    private static partial int marvin_repair_mode_slow(int mode);
    public static bool RepairModeSlow(MarvinRepairMode mode) => marvin_repair_mode_slow((int)mode) != 0;

    [LibraryImport(Lib)]
    private static partial int marvin_repair_mode_slow_tape(int mode);
    public static bool RepairModeSlowTape(MarvinRepairMode mode) => marvin_repair_mode_slow_tape((int)mode) != 0;

    [LibraryImport(Lib)]
    private static partial void marvin_repair_apply(ref MarvinCaptureOpts o, MarvinKind kind, int on, int mode, int speed, int deckSlowPlay);
    /// <summary>Into the capture options: Retry, RetrySlow, SlowPlay, SlowPlaySpeed (speed: a SlowSpeedValue).</summary>
    public static void RepairApply(ref MarvinCaptureOpts o, MarvinKind kind, bool on, MarvinRepairMode mode, int speed, int deckSlowPlay) =>
        marvin_repair_apply(ref o, kind, on ? 1 : 0, (int)mode, speed, deckSlowPlay);

    [LibraryImport(Lib)]
    private static partial int marvin_slow_speed_count();
    public static int SlowSpeedCount() => marvin_slow_speed_count();

    [LibraryImport(Lib)]
    private static partial nint marvin_slow_speed_label(int item);
    public static string SlowSpeedLabel(int item) => PtrToUtf8(marvin_slow_speed_label(item));

    [LibraryImport(Lib)]
    private static partial void marvin_format_slow_speed_label(in MarvinStatusSnapshot st, int item, byte* out_, nuint cap);
    /// <summary>The same with what is known of the connected deck.</summary>
    public static string FormatSlowSpeedLabel(in MarvinStatusSnapshot st, int item)
    {
        const int cap = 64;
        byte* buf = stackalloc byte[cap];
        marvin_format_slow_speed_label(in st, item, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial nint marvin_slow_speed_text(int item);
    public static string SlowSpeedText(int item) => PtrToUtf8(marvin_slow_speed_text(item));

    [LibraryImport(Lib)]
    private static partial int marvin_slow_speed_value(int item);
    public static int SlowSpeedValue(int item) => marvin_slow_speed_value(item);

    [LibraryImport(Lib)]
    private static partial int marvin_slow_speed_item(int value);
    public static int SlowSpeedItem(int value) => marvin_slow_speed_item(value);

    [LibraryImport(Lib)]
    private static partial int marvin_slow_speed_allowed(int item, uint missing);
    public static bool SlowSpeedAllowed(int item, uint missing) => marvin_slow_speed_allowed(item, missing) != 0;

    [LibraryImport(Lib)]
    private static partial nint marvin_stop_minutes_label(int which, int slowPlay);
    /// <summary>The label of "Stop after" (0) or "Stop no signal" (1): the minutes are tape time in slow motion.</summary>
    public static string StopMinutesLabel(int which, bool slowPlay) => PtrToUtf8(marvin_stop_minutes_label(which, slowPlay ? 1 : 0));

    [LibraryImport(Lib)]
    private static partial nint marvin_stop_minutes_help(int which, int analog);
    /// <summary>The tooltip of "Stop after" (0) or "Stop no signal" (1).</summary>
    public static string StopMinutesHelp(int which, bool analog) => PtrToUtf8(marvin_stop_minutes_help(which, analog ? 1 : 0));

    [LibraryImport(Lib)]
    private static partial void marvin_fit_rect(int darNum, int darDen, int w, int h, out int x, out int y, out int rw, out int rh);
    public static void FitRect(int darNum, int darDen, int w, int h, out int x, out int y, out int rw, out int rh) =>
        marvin_fit_rect(darNum, darDen, w, h, out x, out y, out rw, out rh);

    [LibraryImport(Lib)]
    private static partial void marvin_yuv_to_rgb_matrix(MarvinMatrix m, int fullRange, float* out_);

    public static float[] YuvToRgbMatrix(MarvinMatrix m, bool fullRange)
    {
        var result = new float[12];
        fixed (float* p = result)
        {
            marvin_yuv_to_rgb_matrix(m, fullRange ? 1 : 0, p);
        }
        return result;
    }

    // ---- audio monitoring -------------------------------------------------------------

    [LibraryImport(Lib)]
    private static partial void marvin_monitor_enable(SafeHandle s, int enabled);
    public static void MonitorEnable(SafeHandle s, bool enabled) => marvin_monitor_enable(s, enabled ? 1 : 0);

    [LibraryImport(Lib)]
    private static partial int marvin_monitor_read(SafeHandle s, short* out_, int maxFrames);

    public static int MonitorRead(SafeHandle s, short[] buffer, int maxFrames)
    {
        fixed (short* p = buffer)
        {
            return marvin_monitor_read(s, p, maxFrames);
        }
    }

    // ---- settings ---------------------------------------------------------------------

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial MarvinStatus marvin_settings_get(string key, byte* out_, nuint cap);

    public static string SettingsGet(string key, string fallback = "")
    {
        const int cap = 1024;
        byte* buf = stackalloc byte[cap];
        var status = marvin_settings_get(key, buf, (nuint)cap);
        return status == MarvinStatus.Ok ? Utf8Fixed.Get(buf, cap) : fallback;
    }

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial MarvinStatus marvin_settings_set(string key, string value);
    public static MarvinStatus SettingsSet(string key, string value) => marvin_settings_set(key, value);

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial MarvinStatus marvin_device_settings_key(string serial, string id, string? key, byte* out_, nuint cap);

    /// <summary>"dev_&lt;ID&gt;." prefix for this unit's own settings (core: marvin_device_settings_key); null if no usable ID.</summary>
    public static string? DeviceSettingsPrefix(string serial, string id)
    {
        const int cap = 256;
        byte* buf = stackalloc byte[cap];
        return marvin_device_settings_key(serial, id, null, buf, (nuint)cap) == MarvinStatus.Ok ? Utf8Fixed.Get(buf, cap) : null;
    }

    // ---- command line: settings + actions (marvin_script_*) ------------------------------

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial MarvinStatus marvin_script_parse(int argc, string[] argv, out nint script, byte* err, nuint errCap);

    [LibraryImport(Lib, EntryPoint = "marvin_script_free")]
    internal static partial void marvin_script_free_raw(nint script);

    [LibraryImport(Lib)]
    private static partial nint marvin_script_help();
    public static string ScriptHelp() => PtrToUtf8(marvin_script_help());

    /// <summary>Parses the command line (WITHOUT the program name).</summary>
    public static MarvinStatus ScriptParse(string[] argv, out MarvinScriptHandle? script, out string error)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        var status = marvin_script_parse(argv.Length, argv, out nint raw, buf, (nuint)cap);
        script = (status == MarvinStatus.Ok && raw != 0) ? new MarvinScriptHandle(raw) : null;
        error = status == MarvinStatus.Ok ? string.Empty : Utf8Fixed.Get(buf, cap);
        return status;
    }

    [LibraryImport(Lib)]
    private static partial int marvin_script_help_requested(SafeHandle script);
    public static bool ScriptHelpRequested(SafeHandle script) => marvin_script_help_requested(script) != 0;

    [LibraryImport(Lib)]
    private static partial nint marvin_script_device(SafeHandle script);
    /// <summary>-d / --device value, or "" when none was given.</summary>
    public static string ScriptDevice(SafeHandle script) => PtrToUtf8(marvin_script_device(script));

    [LibraryImport(Lib)]
    private static partial int marvin_script_debug(SafeHandle script);
    /// <summary>--debug was given.</summary>
    public static bool ScriptDebug(SafeHandle script) => marvin_script_debug(script) != 0;

    [LibraryImport(Lib)]
    private static partial int marvin_script_exit_when_done(SafeHandle script);
    /// <summary>--exit-when-done was given.</summary>
    public static bool ScriptExitWhenDone(SafeHandle script) => marvin_script_exit_when_done(script) != 0;

    [LibraryImport(Lib)]
    private static partial int marvin_script_needs_session(SafeHandle script);
    public static bool ScriptNeedsSession(SafeHandle script) => marvin_script_needs_session(script) != 0;

    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_script_settings(SafeHandle script, ref MarvinScriptSettings out_);
    public static MarvinScriptSettings ScriptSettings(SafeHandle script)
    {
        var st = MarvinScriptSettings.Create();
        marvin_script_settings(script, ref st);
        return st;
    }

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial void marvin_set_replay_file(string path);
    /// <summary>Makes a recording show up as a "replay:&lt;name&gt;" device (marvin_set_replay_file).</summary>
    public static void SetReplayFile(string path) => marvin_set_replay_file(path);

    [LibraryImport(Lib)]
    private static partial MarvinStatus marvin_script_run(SafeHandle s, SafeHandle script);
    public static MarvinStatus ScriptRun(SafeHandle s, SafeHandle script) => marvin_script_run(s, script);
}
