using System;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.Marshalling;
using System.Text;

namespace PinnacleCapture.Interop;

/// <summary>
/// Source-generated P/Invoke bindings for every function in
/// src/api/pin_api.h ("marvin-core", per the Windows app naming in
/// the plan's "Changes after your review"). Raw [LibraryImport] declarations
/// are private/internal; each has a friendlier public wrapper that deals
/// with pinning, SafeHandle, and the fixed-size embedded UTF-8 strings.
///
/// Size-versioned structs the library *fills* are passed by `ref`, never
/// `out`: the header requires the caller to set `size` before the call,
/// and the source generator zero-initialises `out` arguments, which would
/// wipe the size and get every call rejected with PIN_ERR_ABI.
/// </summary>
public static unsafe partial class Native
{
    private const string Lib = "marvin-core.dll";

    // ---- basics -----------------------------------------------------

    [LibraryImport(Lib)]
    private static partial uint pin_api_version();

    [LibraryImport(Lib)]
    private static partial nint pin_version_string();

    [LibraryImport(Lib)]
    private static partial nint pin_strerror(PinStatus s);

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial PinStatus pin_set_firmware_dir(string utf8Dir);

    public static uint ApiVersion() => pin_api_version();
    public static string VersionString() => PtrToUtf8(pin_version_string());
    public static string StrError(PinStatus s) => PtrToUtf8(pin_strerror(s));

    [LibraryImport(Lib)]
    private static partial nint pin_error_text(PinStatus s);
    /// <summary>The error as whole sentences for the user, with what to do (StrError is for logs and the command line).</summary>
    public static string ErrorText(PinStatus s) => PtrToUtf8(pin_error_text(s));
    public static PinStatus SetFirmwareDir(string dir) => pin_set_firmware_dir(dir);

    private static string PtrToUtf8(nint p) => p == 0 ? string.Empty : (Marshal.PtrToStringUTF8(p) ?? string.Empty);

    [LibraryImport(Lib)]
    private static partial nint pin_app_version();

    /// <summary>The application version ("1.0"), the core's VERSION file.</summary>
    public static string AppVersion() => PtrToUtf8(pin_app_version());

    [LibraryImport(Lib)]
    private static partial nint pin_app_build_date();

    /// <summary>The day the core was built ("2026-12-23").</summary>
    public static string AppBuildDate() => PtrToUtf8(pin_app_build_date());

    [LibraryImport(Lib)]
    private static partial nint pin_app_about();

    /// <summary>What the app is, for the About box (the core's text, the same in every GUI).</summary>
    public static string AppAbout() => PtrToUtf8(pin_app_about());

    // ---- update check ---------------------------------------------------

    [LibraryImport(Lib)]
    private static partial int pin_update_refresh(ref PinUpdateInfo info, uint timeoutMs);

    [LibraryImport(Lib)]
    private static partial void pin_format_update(in PinUpdateInfo info, byte* out_, nuint cap);

    /// <summary>Blocking (network, at most once a week: otherwise the last result is used), so run it
    /// off the UI thread. True = a newer version is known, <paramref name="info"/> describes it.</summary>
    public static bool UpdateRefresh(out PinUpdateInfo info, uint timeoutMs)
    {
        info = PinUpdateInfo.Create();
        return pin_update_refresh(ref info, timeoutMs) != 0 && info.Available != 0;
    }

    /// <summary>"MarvinCapture 1.1 is available (you have 1.0)."</summary>
    public static string FormatUpdate(in PinUpdateInfo info)
    {
        const int cap = 256;
        byte* buf = stackalloc byte[cap];
        pin_format_update(in info, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    // ---- devices ------------------------------------------------------

    // pin_enumerate() is not used here: it talks to the devices (USB, a GUID probe), which the
    // UI thread must not wait for. DevicesList() gives the device watcher's last list instead.

    [LibraryImport(Lib)]
    private static partial int pin_devices_list(PinDeviceInfo[] out_, int max);

    /// <summary>
    /// The device list for the UI thread: the last one the core's device watcher made, without
    /// waiting for USB (pin_devices_list). null while the first list is still being made; the
    /// device watch (<see cref="DevicesWait"/>) then reports it.
    /// </summary>
    public static PinDeviceInfo[]? DevicesList(int max = 16)
    {
        var buf = new PinDeviceInfo[max];
        for (int i = 0; i < max; i++)
        {
            buf[i] = PinDeviceInfo.Create();
        }
        int count = pin_devices_list(buf, max);
        if (count < 0)
        {
            return null;
        }
        int n = Math.Min(count, max);
        if (n == buf.Length)
        {
            return buf;
        }
        var trimmed = new PinDeviceInfo[n];
        Array.Copy(buf, trimmed, n);
        return trimmed;
    }

    [LibraryImport(Lib)]
    private static partial nint pin_devices_list_text(int count);

    /// <summary>The short status while no device is open: "Looking for devices…" (-1), "No device connected" (0), "No device open".</summary>
    public static string DevicesListText(int count) => PtrToUtf8(pin_devices_list_text(count));

    [LibraryImport(Lib)]
    private static partial nint pin_usb_hub_hint();

    /// <summary>The core's advice for a device behind a USB hub (platform tool included).</summary>
    public static string UsbHubHint() => PtrToUtf8(pin_usb_hub_hint());

    [LibraryImport(Lib)]
    private static partial int pin_perf_check();

    [LibraryImport(Lib)]
    private static partial nint pin_perf_text(int kind);

    /// <summary>PIN_PERF_POWER_PLAN: the Windows power plan is Power saver or Balanced.</summary>
    public const int PerfPowerPlan = 0x2;

    /// <summary>Bitmask of the core's host performance recommendations that apply now (PIN_PERF_*).</summary>
    public static int PerfCheck() => pin_perf_check();

    /// <summary>The core's message for one PIN_PERF_* bit.</summary>
    public static string PerfText(int kind) => PtrToUtf8(pin_perf_text(kind));

    [LibraryImport(Lib)]
    private static partial int pin_devices_wait(int timeoutMs);

    [LibraryImport(Lib)]
    private static partial void pin_devices_wake();

    /// <summary>Blocks until devices were plugged/unplugged or another process changed a device's
    /// lock state: 1 = changed, 0 = timeout or woken, &lt;0 = error.</summary>
    public static int DevicesWait(int timeoutMs) => pin_devices_wait(timeoutMs);

    /// <summary>Makes a pending <see cref="DevicesWait"/> return immediately (shutdown).</summary>
    public static void DevicesWake() => pin_devices_wake();

    // ---- sessions -------------------------------------------------------

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial PinStatus pin_open(string deviceId, out nint outSession);

    [LibraryImport(Lib, EntryPoint = "pin_close_async")]
    internal static partial void pin_close_async_raw(nint s);

    [LibraryImport(Lib)]
    private static partial int pin_close_wait(int timeoutMs);

    /// <summary>Waits for the sessions still being closed (pin_close_async); returns how many are left.</summary>
    public static int CloseWait(int timeoutMs) => pin_close_wait(timeoutMs);

    public static PinStatus Open(string deviceId, out PinSessionHandle? session)
    {
        var status = pin_open(deviceId, out nint raw);
        session = (status == PinStatus.Ok && raw != 0) ? new PinSessionHandle(raw, true) : null;
        return status;
    }

    [LibraryImport(Lib)]
    private static partial PinStatus pin_set_input(SafeHandle s, PinInput input);
    public static PinStatus SetInput(SafeHandle s, PinInput input) => pin_set_input(s, input);

    [LibraryImport(Lib)]
    private static partial int pin_input_available(PinInput input, byte* why, nuint whyCap);

    [LibraryImport(Lib)]
    private static partial int pin_capture_image_available(int image, byte* why, nuint whyCap);

    /// <summary>
    /// Whether the core offers the analog capture image on this platform (pin_capture_image_available;
    /// 0 = acap, 1 = araw, the software decoder's): the decoder choice is shown only when araw is.
    /// </summary>
    public static bool CaptureImageAvailable(int image)
    {
        const int cap = 256;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        try
        {
            return pin_capture_image_available(image, buf, (nuint)cap) != 0;
        }
        catch (EntryPointNotFoundException)
        {
            return image == 0;
        }
    }

    /// <summary>
    /// Whether this build can bring up the input at all (pin_input_available): DV always; the analog
    /// inputs when the core has its analog source (our acap / araw images). why = the reason for the
    /// user when not.
    /// </summary>
    public static bool InputAvailable(PinInput input, out string why)
    {
        const int cap = 256;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        int ok;
        try
        {
            ok = pin_input_available(input, buf, (nuint)cap);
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
    private static partial nint pin_std_name(PinStd std);
    public static string StdName(PinStd std) => PtrToUtf8(pin_std_name(std));

    [LibraryImport(Lib)]
    private static partial int pin_std_list(PinStd* out_, int cap);
    /// <summary>The standards a GUI offers, in display order (Auto first).</summary>
    public static PinStd[] StdList()
    {
        const int cap = (int)PinStd.Count;
        PinStd* buf = stackalloc PinStd[cap];
        int n = pin_std_list(buf, cap);
        return new System.ReadOnlySpan<PinStd>(buf, System.Math.Min(n, cap)).ToArray();
    }

    [LibraryImport(Lib)]
    private static partial int pin_format_std_item(PinStd std, int software, byte* out_, nuint cap);
    /// <summary>A standard's list entry with that decoder chosen; false: grey it out (the text says why).</summary>
    public static bool StdItem(PinStd std, bool software, out string text)
    {
        const int cap = 96;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        int ok = pin_format_std_item(std, software ? 1 : 0, buf, (nuint)cap);
        text = Utf8Fixed.Get(buf, cap);
        return ok != 0;
    }

    [LibraryImport(Lib)]
    private static partial int pin_format_decoder_item(int decoder, PinStd std, byte* out_, nuint cap);
    /// <summary>A decoder's list entry with that standard chosen; false: grey it out (the text says why).</summary>
    public static bool DecoderItem(int decoder, PinStd std, out string text)
    {
        const int cap = 96;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        int ok = pin_format_decoder_item(decoder, std, buf, (nuint)cap);
        text = Utf8Fixed.Get(buf, cap);
        return ok != 0;
    }

    [LibraryImport(Lib)]
    private static partial PinStatus pin_set_standard(SafeHandle s, PinStd std);
    public static PinStatus SetStandard(SafeHandle s, PinStd std) => pin_set_standard(s, std);

    [LibraryImport(Lib)]
    private static partial PinStatus pin_get_control(SafeHandle s, PinControl c, ref PinControlInfo out_);
    public static PinStatus GetControl(SafeHandle s, PinControl c, out PinControlInfo info)
    {
        info = PinControlInfo.Create();
        return pin_get_control(s, c, ref info);
    }

    [LibraryImport(Lib)]
    private static partial PinStatus pin_control_defaults(PinControl c, ref PinControlInfo out_);
    /// <summary>The control's label, range and default without a session.</summary>
    public static PinStatus ControlDefaults(PinControl c, out PinControlInfo info)
    {
        info = PinControlInfo.Create();
        return pin_control_defaults(c, ref info);
    }

    [LibraryImport(Lib)]
    private static partial PinStatus pin_set_control(SafeHandle s, PinControl c, int value);
    public static PinStatus SetControl(SafeHandle s, PinControl c, int value) => pin_set_control(s, c, value);

    [LibraryImport(Lib)]
    private static partial PinControlKind pin_control_kind(PinControl c);
    /// <summary>Slider, toggle or choice (no session needed).</summary>
    public static PinControlKind ControlKind(PinControl c) => pin_control_kind(c);

    [LibraryImport(Lib)]
    private static unsafe partial int pin_control_linked(PinControl c, int value, PinControl* ctl, int* val, int cap);

    /// <summary>The other controls to set when the user changes <paramref name="c"/> (pin_control_linked).</summary>
    public static unsafe (PinControl Control, int Value)[] ControlLinked(PinControl c, int value)
    {
        const int Cap = 4;
        PinControl* ctl = stackalloc PinControl[Cap];
        int* val = stackalloc int[Cap];
        var linked = new (PinControl, int)[Math.Min(pin_control_linked(c, value, ctl, val, Cap), Cap)];
        for (int i = 0; i < linked.Length; i++)
        {
            linked[i] = (ctl[i], val[i]);
        }
        return linked;
    }

    [LibraryImport(Lib)]
    private static partial void pin_format_control_value(PinControl c, int value, byte* out_, nuint cap);
    /// <summary>"+1.5 dB", "-2 px", "Wide (1000 kHz)", "On", or the number.</summary>
    public static string FormatControlValue(PinControl c, int value)
    {
        const int cap = 64;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        pin_format_control_value(c, value, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial nint pin_control_help(PinControl c, int software);
    /// <summary>What the control does, for a tooltip; "" for none.</summary>
    public static string ControlHelp(PinControl c, bool software) => PtrToUtf8(pin_control_help(c, software ? 1 : 0));

    [LibraryImport(Lib)]
    private static partial nint pin_control_label(PinControl c, int software);
    /// <summary>The control's label with the hardware or the software decoder.</summary>
    public static string ControlLabel(PinControl c, bool software) => PtrToUtf8(pin_control_label(c, software ? 1 : 0));

    [LibraryImport(Lib)]
    private static partial void pin_control_live_text(SafeHandle s, PinControl c, byte* out_, nuint cap);
    /// <summary>Current measurements for the control's tooltip; "" for none.</summary>
    public static string ControlLiveText(SafeHandle s, PinControl c)
    {
        const int cap = 160;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        pin_control_live_text(s, c, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial int pin_decoder_option_list(int software, PinControl* out_, int cap);
    /// <summary>The Additional options in display order for the hardware or the software decoder:
    /// <see cref="PinControl.Decoder"/> first, then that decoder's options.</summary>
    public static PinControl[] DecoderOptionList(bool software)
    {
        const int cap = (int)PinControl.Count;
        PinControl* buf = stackalloc PinControl[cap];
        int n = pin_decoder_option_list(software ? 1 : 0, buf, cap);
        var list = new PinControl[System.Math.Min(n, cap)];
        for (int i = 0; i < list.Length; i++)
        {
            list[i] = buf[i];
        }
        return list;
    }

    [LibraryImport(Lib)]
    private static partial nint pin_control_group(PinControl c, int software);
    /// <summary>The header of the group the option starts in that list, else "".</summary>
    public static string ControlGroup(PinControl c, bool software) => PtrToUtf8(pin_control_group(c, software ? 1 : 0));

    [LibraryImport(Lib)]
    private static partial nint pin_control_note(PinControl c);
    /// <summary>A note shown under the control itself, else "".</summary>
    public static string ControlNote(PinControl c) => PtrToUtf8(pin_control_note(c));

    [LibraryImport(Lib)]
    private static partial nint pin_control_disabled_text(PinControl c);
    /// <summary>Why the control may be greyed out, shown under it while it is; "" for none.</summary>
    public static string ControlDisabledText(PinControl c) => PtrToUtf8(pin_control_disabled_text(c));

    // ---- deck -------------------------------------------------------------

    [LibraryImport(Lib)]
    private static partial PinStatus pin_deck(SafeHandle s, PinDeckCmd cmd);
    public static PinStatus Deck(SafeHandle s, PinDeckCmd cmd) => pin_deck(s, cmd);

    // the playback speed menu: items, labels and separators are the core's
    [LibraryImport(Lib)]
    private static partial int pin_deck_speed_count();
    public static int DeckSpeedCount() => pin_deck_speed_count();

    [LibraryImport(Lib)]
    private static partial nint pin_deck_speed_label(int i);
    public static string DeckSpeedLabel(int i) => PtrToUtf8(pin_deck_speed_label(i));

    [LibraryImport(Lib)]
    private static partial int pin_deck_speed_starts_group(int i);
    public static bool DeckSpeedStartsGroup(int i) => pin_deck_speed_starts_group(i) != 0;

    [LibraryImport(Lib)]
    private static partial PinStatus pin_deck_speed(SafeHandle s, int i);
    public static PinStatus DeckSpeed(SafeHandle s, int i) => pin_deck_speed(s, i);

    // ---- formats ------------------------------------------------------------

    [LibraryImport(Lib)]
    private static partial int pin_formats(PinKind kind, PinFormatInfo[] out_, int max);

    public static PinFormatInfo[] Formats(PinKind kind, int max = 16)
    {
        var buf = new PinFormatInfo[max];
        for (int i = 0; i < max; i++)
        {
            buf[i] = PinFormatInfo.Create();
        }
        int count = pin_formats(kind, buf, max);
        int n = Math.Min(count, max);
        if (n == buf.Length)
        {
            return buf;
        }
        var trimmed = new PinFormatInfo[n];
        Array.Copy(buf, trimmed, n);
        return trimmed;
    }

    [LibraryImport(Lib)]
    private static partial PinStatus pin_format_info(PinFormat f, ref PinFormatInfo out_);
    public static PinStatus FormatInfo(PinFormat f, out PinFormatInfo info)
    {
        info = PinFormatInfo.Create();
        return pin_format_info(f, ref info);
    }

    [LibraryImport(Lib)]
    private static partial int pin_encoders_probe();

    /// <summary>
    /// Opens each H.264 / HEVC encoder once (blocking, typically 50-300 ms each; cached) and returns
    /// the PIN_ENC_* mask of those that opened. Run it on a worker thread at startup: the first
    /// <see cref="Formats"/> call of the analog or DV kind otherwise runs it on its caller's thread.
    /// </summary>
    public static int EncodersProbe()
    {
        try
        {
            return pin_encoders_probe();
        }
        catch (EntryPointNotFoundException)
        {
            return 0; // older core: no such formats
        }
    }

    [LibraryImport(Lib)]
    private static partial void pin_format_warning(PinFormat f, byte* out_, nuint cap);

    /// <summary>The paragraph to show when format f is picked (the H.264 / HEVC formats are lossy), or "".</summary>
    public static string FormatWarning(PinFormat f)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        try
        {
            pin_format_warning(f, buf, (nuint)cap);
        }
        catch (EntryPointNotFoundException)
        {
            return string.Empty;
        }
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void pin_format_title_help(PinInput input, PinFormat format, PinFormat formatHdv,
                                                      byte* out_, nuint cap);

    /// <summary>
    /// Help text of a "name and title" field, naming the selected formats that store the title and
    /// those that have none. input Dv: the DV input's field (format = the DV format, formatHdv = the
    /// HDV format); an analog input: the analog field (formatHdv is ignored). PinFormat.Count for a
    /// list that is still empty.
    /// </summary>
    public static string FormatTitleHelp(PinInput input, PinFormat format, PinFormat formatHdv)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        try
        {
            pin_format_title_help(input, format, formatHdv, buf, (nuint)cap);
        }
        catch (EntryPointNotFoundException)
        {
            return string.Empty;
        }
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void pin_format_aspect_help(PinFormat f, byte* out_, nuint cap);

    /// <summary>Help text of format f's aspect drop-down: what it does, or (a format that stores no
    /// aspect, PinFormatInfo.SupportsAspect 0) why it is disabled and which formats store one.</summary>
    public static string FormatAspectHelp(PinFormat f)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        try
        {
            pin_format_aspect_help(f, buf, (nuint)cap);
        }
        catch (EntryPointNotFoundException)
        {
            return string.Empty;
        }
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void pin_format_kind_help(PinKind kind, byte* out_, nuint cap);

    /// <summary>Tooltip of a kind's format drop-down (AVI / MOV need a clean finish; HDV: MOV / MKV are not truly lossless), or "".</summary>
    public static string FormatKindHelp(PinKind kind)
    {
        const int cap = 1024;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        try
        {
            pin_format_kind_help(kind, buf, (nuint)cap);
        }
        catch (EntryPointNotFoundException)
        {
            return string.Empty;
        }
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void pin_format_scene_split_help(PinFormat f, byte* out_, nuint cap);

    /// <summary>Help text of the "split into scenes" option for format f: what it does, or why it is
    /// always on (PinFormatInfo.SceneSplitForced) or not available.</summary>
    public static string FormatSceneSplitHelp(PinFormat f)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        try
        {
            pin_format_scene_split_help(f, buf, (nuint)cap);
        }
        catch (EntryPointNotFoundException)
        {
            return string.Empty;
        }
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial PinStatus pin_format_options(PinFormat f, ref PinFormatOptions out_);

    /// <summary>Which format settings apply to f, with the core's labels, ranges and help texts.</summary>
    public static PinStatus FormatOptions(PinFormat f, out PinFormatOptions options)
    {
        options = PinFormatOptions.Create();
        try
        {
            return pin_format_options(f, ref options);
        }
        catch (EntryPointNotFoundException)
        {
            return PinStatus.ErrInternal;
        }
    }

    [LibraryImport(Lib)]
    private static partial void pin_format_quality_hint(PinFormat f, int videoQuality, int deinterlace, int is60Hz,
                                                        byte* out_, nuint cap);

    /// <summary>"About 2.9 GB per hour (6.4 Mbit/s)" for one quality setting of an H.264 / HEVC format, else "".</summary>
    public static string FormatQualityHint(PinFormat f, int videoQuality, int deinterlace, bool is60Hz)
    {
        const int cap = 128;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        try
        {
            pin_format_quality_hint(f, videoQuality, deinterlace, is60Hz ? 1 : 0, buf, (nuint)cap);
        }
        catch (EntryPointNotFoundException)
        {
            return string.Empty;
        }
        return Utf8Fixed.Get(buf, cap);
    }

    // ---- capture --------------------------------------------------------------

    [LibraryImport(Lib)]
    private static partial void pin_capture_opts_defaults(ref PinCaptureOpts o);

    [LibraryImport(Lib)]
    private static partial void pin_retry_setting_range(int which, out int min, out int max, out int def);

    [LibraryImport(Lib)]
    private static partial nint pin_retry_setting_help(int which);

    /// <summary>Which retry setting: the order pin_retry_setting_range() / _help() number them.</summary>
    public enum RetrySetting { Attempts = 0, WindowSeconds = 1, PrerollSeconds = 2, Trigger = 3, Checkbox = 4, Mode = 5, Storage = 6, WholeTapeNote = 7, IgnoreStartSeconds = 8, Wind = 9 }

    /// <summary>Range and default of a retry setting (attempts, window, preroll), from the core.</summary>
    public static (int Min, int Max, int Default) RetrySettingRange(RetrySetting which)
    {
        try
        {
            pin_retry_setting_range((int)which, out int lo, out int hi, out int def);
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

    /// <summary>The core's help text (tooltip) of a retry setting or the retry check box.</summary>
    public static string RetrySettingHelp(RetrySetting which)
    {
        try
        {
            return PtrToUtf8(pin_retry_setting_help((int)which));
        }
        catch (EntryPointNotFoundException)
        {
            return string.Empty;
        }
    }

    [LibraryImport(Lib)]
    private static partial void pin_format_retry_status(in PinStatusSnapshot st, byte* out_, nuint cap);

    [LibraryImport(Lib)]
    private static partial void pin_format_retry_tooltip(in PinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>The retry in one line ("Retry 2/3: re-reading 14 s at slow 2 (0.33x), 5 bad left"), "" when the capture does not retry.</summary>
    public static string FormatRetryStatus(in PinStatusSnapshot st)
    {
        const int cap = PinLimits.TextMax;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        try
        {
            pin_format_retry_status(in st, buf, (nuint)cap);
        }
        catch (EntryPointNotFoundException)
        {
            return string.Empty;
        }
        return Utf8Fixed.Get(buf, cap);
    }

    /// <summary>The retry counts, the learned wind speed and the camera's name, several lines (tooltip).</summary>
    public static string FormatRetryTooltip(in PinStatusSnapshot st)
    {
        const int cap = 1024;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        try
        {
            pin_format_retry_tooltip(in st, buf, (nuint)cap);
        }
        catch (EntryPointNotFoundException)
        {
            return string.Empty;
        }
        return Utf8Fixed.Get(buf, cap);
    }

    public static PinCaptureOpts CaptureOptsDefaults()
    {
        var o = PinCaptureOpts.Create();
        pin_capture_opts_defaults(ref o);
        return o;
    }

    [LibraryImport(Lib)]
    private static partial PinStatus pin_check_output(SafeHandle s, in PinCaptureOpts o, ref PinOutputCheck out_);
    public static PinStatus CheckOutput(SafeHandle s, in PinCaptureOpts o, out PinOutputCheck check)
    {
        check = PinOutputCheck.Create();
        return pin_check_output(s, in o, ref check);
    }

    [LibraryImport(Lib)]
    private static partial int pin_format_output_question(in PinOutputCheck c, byte* title, nuint titleCap, byte* text, nuint textCap);
    /// <summary>What to ask before the capture starts (all but a taken name, Collision); null for nothing.</summary>
    public static (string Title, string Text)? OutputQuestion(in PinOutputCheck check)
    {
        const int titleCap = 64, textCap = 512;
        byte* title = stackalloc byte[titleCap];
        byte* text = stackalloc byte[textCap];
        return pin_format_output_question(in check, title, (nuint)titleCap, text, (nuint)textCap) != 0
            ? (Utf8Fixed.Get(title, titleCap), Utf8Fixed.Get(text, textCap)) : null;
    }

    [LibraryImport(Lib)]
    private static partial PinStatus pin_capture_start(SafeHandle s, in PinCaptureOpts o, int overwrite);
    public static PinStatus CaptureStart(SafeHandle s, in PinCaptureOpts o, bool overwrite) =>
        pin_capture_start(s, in o, overwrite ? 1 : 0);

    [LibraryImport(Lib)]
    private static partial PinStatus pin_set_output_hint(SafeHandle s, in PinCaptureOpts o);

    /// <summary>
    /// Tells the core where the next capture would go (path + formats) so the
    /// status snapshot can report free space / time left before capturing.
    /// Added to the API by the engine workstream; an older core without the
    /// export just reports ErrInternal here instead of throwing.
    /// </summary>
    public static PinStatus SetOutputHint(SafeHandle s, in PinCaptureOpts o)
    {
        try
        {
            return pin_set_output_hint(s, in o);
        }
        catch (EntryPointNotFoundException)
        {
            return PinStatus.ErrInternal;
        }
    }

    [LibraryImport(Lib)]
    private static partial PinStatus pin_reset_counters(SafeHandle s);

    /// <summary>Zeroes the frame counters; only while READY with no video coming in, else ErrState.</summary>
    public static PinStatus ResetCounters(SafeHandle s) => pin_reset_counters(s);

    [LibraryImport(Lib)]
    private static partial nint pin_counters_reset_hint(PinState state, int signal);

    /// <summary>"Click to reset the counters" while <see cref="ResetCounters"/> is allowed, else "".</summary>
    public static string CountersResetHint(PinState state, bool signal) =>
        PtrToUtf8(pin_counters_reset_hint(state, signal ? 1 : 0));

    [LibraryImport(Lib)]
    private static partial PinStatus pin_capture_stop(SafeHandle s);
    public static PinStatus CaptureStop(SafeHandle s) => pin_capture_stop(s);

    /// <summary>stopDeck: 1 = never send deck Stop, 2 = always (see PIN_STOP_DECK_*).</summary>
    [LibraryImport(Lib)]
    private static partial PinStatus pin_capture_stop_ex(SafeHandle s, int stopDeck);
    public static PinStatus CaptureStop(SafeHandle s, bool stopDeck) => pin_capture_stop_ex(s, stopDeck ? 2 : 1);

    /// <summary>Stops the way the capture was started: deck Stop only if it was started with the deck (PIN_STOP_DECK_AS_STARTED).</summary>
    public static PinStatus CaptureStopAsStarted(SafeHandle s) => pin_capture_stop_ex(s, 0);

    // ---- status -----------------------------------------------------------------

    [LibraryImport(Lib)]
    private static partial PinStatus pin_get_status(SafeHandle s, ref PinStatusSnapshot out_);
    public static PinStatus GetStatus(SafeHandle s, out PinStatusSnapshot status)
    {
        status = PinStatusSnapshot.Create();
        return pin_get_status(s, ref status);
    }

    [LibraryImport(Lib)]
    private static partial PinStatus pin_get_capture_end_status(SafeHandle s, ref PinStatusSnapshot out_);

    [LibraryImport(Lib)]
    private static partial void pin_format_capture_notification(in PinStatusSnapshot st, byte* title, nuint titleCap,
                                                                byte* body, nuint bodyCap);

    /// <summary>The notification for the capture that ended last in this session; null if none has.
    /// SavedFile: the last file it saved, "" for none.</summary>
    public static (string Title, string Body, string SavedFile)? CaptureEndNotification(SafeHandle s)
    {
        var st = PinStatusSnapshot.Create();
        if (pin_get_capture_end_status(s, ref st) != PinStatus.Ok)
        {
            return null;
        }
        const int titleCap = 320, bodyCap = 512;
        byte* title = stackalloc byte[titleCap];
        byte* body = stackalloc byte[bodyCap];
        pin_format_capture_notification(in st, title, (nuint)titleCap, body, (nuint)bodyCap);
        return (Utf8Fixed.Get(title, titleCap), Utf8Fixed.Get(body, bodyCap), st.SavedFile);
    }

    [LibraryImport(Lib)]
    private static partial void pin_format_status_line(in PinStatusSnapshot st, byte* out_, nuint cap);

    public static string FormatStatusLine(in PinStatusSnapshot st)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        pin_format_status_line(in st, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial PinStatus pin_get_device_buffers(SafeHandle s, ref PinDeviceBuffers out_);
    /// <summary>How full the unit's own buffers got over the last 5 minutes (pin_get_device_buffers).</summary>
    public static PinStatus GetDeviceBuffers(SafeHandle s, out PinDeviceBuffers d)
    {
        d = PinDeviceBuffers.Create();
        return pin_get_device_buffers(s, ref d);
    }

    [LibraryImport(Lib)]
    private static partial void pin_format_device_buffers(in PinDeviceBuffers d, byte* out_, nuint cap);

    /// <summary>The core's tooltip text for the unit's buffers ("" before a stream).</summary>
    public static string FormatDeviceBuffers(in PinDeviceBuffers d)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        pin_format_device_buffers(in d, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial int pin_stop_reason_abnormal(PinStopReason reason);

    /// <summary>The core's rule: a capture that ended this way failed or lost something (dialog), else it ended normally (status bar).</summary>
    public static bool StopReasonAbnormal(PinStopReason reason) => pin_stop_reason_abnormal(reason) != 0;

    [LibraryImport(Lib)]
    private static partial void pin_format_remaining(double seconds, byte* out_, nuint cap);

    /// <summary>"5m30s" for a stop countdown (formatted by the core so every GUI agrees).</summary>
    public static string FormatRemaining(double seconds)
    {
        const int cap = 32;
        byte* buf = stackalloc byte[cap];
        pin_format_remaining(seconds, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial int pin_format_stop_countdown(in PinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>"Stopping capture in 1m30s" while the no-signal countdown runs, else "".</summary>
    public static string FormatStopCountdown(in PinStatusSnapshot st)
    {
        const int cap = 96;
        byte* buf = stackalloc byte[cap];
        return pin_format_stop_countdown(in st, buf, (nuint)cap) != 0 ? Utf8Fixed.Get(buf, cap) : "";
    }

    [LibraryImport(Lib)]
    private static partial int pin_format_stop_line(in PinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>The line under the stop button: "Stopping in 12m30s", or "".</summary>
    public static string FormatStopLine(in PinStatusSnapshot st)
    {
        const int cap = 96;
        byte* buf = stackalloc byte[cap];
        return pin_format_stop_line(in st, buf, (nuint)cap) != 0 ? Utf8Fixed.Get(buf, cap) : "";
    }

    [LibraryImport(Lib)]
    private static partial PinProgressMode pin_status_progress(in PinStatusSnapshot st, double idleTotalS,
                                                               double durationTotalS, ref double fraction);

    /// <summary>Taskbar progress mode and fraction (0..1) for a status snapshot, decided by the core.</summary>
    public static PinProgressMode StatusProgress(in PinStatusSnapshot st, double idleTotalS, double durationTotalS,
                                                 out double fraction)
    {
        fraction = 0;
        return pin_status_progress(in st, idleTotalS, durationTotalS, ref fraction);
    }

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial void pin_format_window_title(in PinStatusSnapshot st, string? deviceName, byte* out_, nuint cap);

    /// <summary>The window title; deviceName null when no unit is selected.</summary>
    public static string FormatWindowTitle(in PinStatusSnapshot st, string? deviceName)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        pin_format_window_title(in st, deviceName, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    // ---- ready-made texts and enable rules ----------------------------------------

    [LibraryImport(Lib)]
    private static partial void pin_format_bytes(ulong bytes, byte* out_, nuint cap);

    /// <summary>"123 B" / "1.5 GB".</summary>
    public static string FormatBytes(ulong bytes)
    {
        const int cap = 32;
        byte* buf = stackalloc byte[cap];
        pin_format_bytes(bytes, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void pin_format_time_left(double seconds, byte* out_, nuint cap);

    /// <summary>"12 h left" (10 h and more) / "2 h 05 min left" / "45 min left".</summary>
    public static string FormatTimeLeft(double seconds)
    {
        const int cap = 48;
        byte* buf = stackalloc byte[cap];
        pin_format_time_left(seconds, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial uint pin_next_file_number(string path);

    /// <summary>pin_capture_opts_t.first_number for a capture to this path: one past the highest "name-NNNN.ext" in its directory.</summary>
    public static uint NextFileNumber(string path) => pin_next_file_number(path);

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial int pin_validate_output_name(string name, byte* reason, nuint cap);

    /// <summary>The core's check of a typed file name (no folder, no drive); null if usable, else the reason to show.</summary>
    public static string? ValidateOutputName(string name)
    {
        const int cap = 256;
        byte* buf = stackalloc byte[cap];
        return pin_validate_output_name(name, buf, (nuint)cap) != 0 ? null : Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial int pin_check_text_lengths(string path, string? title, byte* reason, nuint cap);

    /// <summary>The core's check that the path and title fit the fixed option fields (they cut silently); null if they fit, else the reason to show. Call with the strings, not with a filled PinCaptureOpts.</summary>
    public static string? CheckTextLengths(string path, string? title)
    {
        const int cap = 256;
        byte* buf = stackalloc byte[cap];
        return pin_check_text_lengths(path, title, buf, (nuint)cap) != 0 ? null : Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial nint pin_deck_state_name(PinDeckState s);
    public static string DeckStateName(PinDeckState s) => PtrToUtf8(pin_deck_state_name(s));

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial void pin_format_deck_state(PinDeckState s, string? camera, byte* out_, nuint cap);

    /// <summary>"Sony DCR-TRV900 — Stopped"; the state alone without a camera name.</summary>
    public static string FormatDeckState(PinDeckState s, string? cameraName)
    {
        const int cap = 160;
        byte* buf = stackalloc byte[cap];
        pin_format_deck_state(s, cameraName, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void pin_format_deck_tip(PinDeckState s, int busy, byte* out_, nuint cap);

    /// <summary>"Deck: Playing", or "Deck: Playing — waiting for the deck to respond" while a command is pending.</summary>
    public static string FormatDeckTip(PinDeckState s, bool busy)
    {
        const int cap = 96;
        byte* buf = stackalloc byte[cap];
        pin_format_deck_tip(s, busy ? 1 : 0, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial int pin_deck_eject_button(PinState state, int deckAvailable, PinDeckState deck, int canEject, out int enabled);

    /// <summary>The Eject button (core rule): returns whether it is shown (a deck that can eject), enabled whether it can be pressed.</summary>
    public static bool DeckEjectButton(PinState state, bool deckAvailable, PinDeckState deck, int canEject, out bool enabled)
    {
        bool shown = pin_deck_eject_button(state, deckAvailable ? 1 : 0, deck, canEject, out int en) != 0;
        enabled = en != 0;
        return shown;
    }

    [LibraryImport(Lib)]
    private static partial int pin_deck_speed_button(PinState state, int deckAvailable, PinDeckState deck);

    /// <summary>Whether the playback speed button is enabled (core rule).</summary>
    public static bool DeckSpeedButton(PinState state, bool deckAvailable, PinDeckState deck) =>
        pin_deck_speed_button(state, deckAvailable ? 1 : 0, deck) != 0;

    [LibraryImport(Lib)]
    private static partial int pin_deck_speed_allowed(PinState state, int deckAvailable, PinDeckState deck, uint missing, int i);

    /// <summary>Whether item i of the playback speed menu is enabled (core rule; missing = the status' DeckSpeedMissing).</summary>
    public static bool DeckSpeedAllowed(PinState state, bool deckAvailable, PinDeckState deck, uint missing, int i) =>
        pin_deck_speed_allowed(state, deckAvailable ? 1 : 0, deck, missing, i) != 0;

    [LibraryImport(Lib)]
    private static partial int pin_deck_cmd_allowed(PinState state, int deckAvailable, PinDeckState deck, PinDeckCmd cmd);

    /// <summary>Whether the deck button for cmd is enabled (core rule; deckAvailable = a camera is on the bus).</summary>
    public static bool DeckCmdAllowed(PinState state, bool deckAvailable, PinDeckState deck, PinDeckCmd cmd) =>
        pin_deck_cmd_allowed(state, deckAvailable ? 1 : 0, deck, cmd) != 0;

    [LibraryImport(Lib)]
    private static partial int pin_capture_action_allowed(PinState state, int deckAvailable, PinCaptureAction action);

    /// <summary>Whether the capture button for this action is enabled (core rule).</summary>
    public static bool CaptureActionAllowed(PinState state, bool deckAvailable, PinCaptureAction action) =>
        pin_capture_action_allowed(state, deckAvailable ? 1 : 0, action) != 0;

    [LibraryImport(Lib)]
    private static partial nint pin_capture_action_help(PinCaptureAction action);
    /// <summary>Tooltip of a DV/HDV capture button.</summary>
    public static string CaptureActionHelp(PinCaptureAction action) => PtrToUtf8(pin_capture_action_help(action));

    [LibraryImport(Lib)]
    private static partial int pin_manual_capture_allowed(PinState state, int deckAvailable, PinDeckState deck, int signal);

    /// <summary>DV/HDV "Manual capture" start is enabled (core rule: READY, and video already arriving or a camera with the deck playing).</summary>
    public static bool ManualCaptureAllowed(PinState state, bool deckAvailable, PinDeckState deck, bool signal) =>
        pin_manual_capture_allowed(state, deckAvailable ? 1 : 0, deck, signal ? 1 : 0) != 0;

    [LibraryImport(Lib)]
    private static partial nint pin_manual_capture_block_text(int deckAvailable, PinDeckState deck, int signal);

    /// <summary>Why the deck blocks Manual capture ("Start playback on the tape first"), "" when it does not (or video is already arriving).</summary>
    public static string ManualCaptureBlockText(bool deckAvailable, PinDeckState deck, bool signal) =>
        PtrToUtf8(pin_manual_capture_block_text(deckAvailable ? 1 : 0, deck, signal ? 1 : 0));

    [LibraryImport(Lib)]
    private static partial int pin_state_is_capturing(PinState state);

    /// <summary>Capturing, Stopping or Rewinding: a capture is running or ending.</summary>
    public static bool StateIsCapturing(PinState state) => pin_state_is_capturing(state) != 0;

    [LibraryImport(Lib)]
    private static partial void pin_format_state(in PinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>"Ready", "Rewinding to the start", ...</summary>
    public static string FormatState(in PinStatusSnapshot st)
    {
        const int cap = 64;
        byte* buf = stackalloc byte[cap];
        pin_format_state(in st, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial int pin_format_status_short(in PinStatusSnapshot st, int behindHub, byte* out_, nuint cap);

    /// <summary>The status bar's first line. <paramref name="hubReady"/>: it is the "Ready (connection via USB hub ...)" text, whose tooltip is the hub hint.</summary>
    public static string FormatStatusShort(in PinStatusSnapshot st, bool behindHub, out bool hubReady)
    {
        const int cap = PinLimits.PathMax + PinLimits.TextMax; // a long file name, then "  ·  " and the retry
        byte* buf = stackalloc byte[cap];
        hubReady = pin_format_status_short(in st, behindHub ? 1 : 0, buf, (nuint)cap) != 0;
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void pin_format_signal(in PinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>"HDV · 1080i25", "S-Video · NTSC", ...</summary>
    public static string FormatSignal(in PinStatusSnapshot st)
    {
        const int cap = 96;
        byte* buf = stackalloc byte[cap];
        pin_format_signal(in st, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial int pin_preview_message(in PinStatusSnapshot st, int hasPicture, int shown, byte* out_, nuint cap);

    /// <summary>Whether the message box over the preview shows, and its text (pin_preview_message: the core
    /// decides, with the box's last state so it does not flash during a device or input switch).</summary>
    public static bool PreviewMessage(in PinStatusSnapshot st, bool hasPicture, bool shown, out string text)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        bool show = pin_preview_message(in st, hasPicture ? 1 : 0, shown ? 1 : 0, buf, (nuint)cap) != 0;
        text = Utf8Fixed.Get(buf, cap);
        return show;
    }

    [LibraryImport(Lib)]
    private static partial int pin_preview_capture_info(in PinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>The last capture's counts below that box's text; "" when there is nothing to show.</summary>
    public static string PreviewCaptureInfo(in PinStatusSnapshot st)
    {
        const int cap = 2048;   // PIN_FRAMES_DETAIL_MAX
        byte* buf = stackalloc byte[cap];
        return pin_preview_capture_info(in st, buf, (nuint)cap) != 0 ? Utf8Fixed.Get(buf, cap) : "";
    }

    [LibraryImport(Lib)]
    private static partial int pin_format_saved_file(in PinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>"Saved tape-0001.avi" after a capture, "" when there is no saved file.</summary>
    public static string FormatSavedFile(in PinStatusSnapshot st)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        return pin_format_saved_file(in st, buf, (nuint)cap) != 0 ? Utf8Fixed.Get(buf, cap) : "";
    }

    [LibraryImport(Lib)]
    private static partial void pin_format_signal_tip(in PinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>"Receiving DV · PAL", "No signal from the camera or deck".</summary>
    public static string FormatSignalTip(in PinStatusSnapshot st)
    {
        const int cap = 160;
        byte* buf = stackalloc byte[cap];
        pin_format_signal_tip(in st, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void pin_format_frames(in PinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>"1.2k · 2 err · 0 missed".</summary>
    public static string FormatFrames(in PinStatusSnapshot st)
    {
        const int cap = 160;
        byte* buf = stackalloc byte[cap];
        pin_format_frames(in st, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void pin_format_frames_detail(in PinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>The frames item's multi-line tooltip.</summary>
    public static string FormatFramesDetail(in PinStatusSnapshot st)
    {
        const int cap = 2048;   // PIN_FRAMES_DETAIL_MAX
        byte* buf = stackalloc byte[cap];
        pin_format_frames_detail(in st, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void pin_format_sizes(in PinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>"1.5 GB (300.0 MB this file)": this capture and the current file.</summary>
    public static string FormatSizes(in PinStatusSnapshot st)
    {
        const int cap = 96;
        byte* buf = stackalloc byte[cap];
        pin_format_sizes(in st, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void pin_format_storage_free(in PinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>"· 20.0 GB free · 95 min left" (either part only when known), else "".</summary>
    public static string FormatStorageFree(in PinStatusSnapshot st)
    {
        const int cap = 160;
        byte* buf = stackalloc byte[cap];
        pin_format_storage_free(in st, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void pin_format_storage_detail(in PinStatusSnapshot st, byte* out_, nuint cap);

    /// <summary>The storage item's multi-line tooltip.</summary>
    public static string FormatStorageDetail(in PinStatusSnapshot st)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        pin_format_storage_detail(in st, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void pin_device_display_name(in PinDeviceInfo d, byte* out_, nuint cap);

    /// <summary>The device's name as device lists show it.</summary>
    public static string DeviceDisplayName(in PinDeviceInfo d)
    {
        const int cap = 160;
        byte* buf = stackalloc byte[cap];
        pin_device_display_name(in d, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial void pin_device_status_text(in PinDeviceInfo d, int capturingHere, byte* out_, nuint cap);

    /// <summary>The device badge: "Capturing", "Ready", "In use", ...</summary>
    public static string DeviceStatusText(in PinDeviceInfo d, bool capturingHere)
    {
        const int cap = 64;
        byte* buf = stackalloc byte[cap];
        pin_device_status_text(in d, capturingHere ? 1 : 0, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib)]
    private static partial int pin_device_unavailable_reason(in PinDeviceInfo d, byte* out_, nuint cap);

    /// <summary>Why the device can't be picked (tooltip), or null when it can.</summary>
    public static string? DeviceUnavailableReason(in PinDeviceInfo d)
    {
        const int cap = 256;
        byte* buf = stackalloc byte[cap];
        return pin_device_unavailable_reason(in d, buf, (nuint)cap) != 0 ? Utf8Fixed.Get(buf, cap) : null;
    }

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial int pin_device_pick_initial(PinDeviceInfo* devs, int n, string? wanted, string? remembered,
                                                       byte* note, nuint cap);

    /// <summary>
    /// The device to open while none is open (pin_device_pick_initial): --device, else the one used last
    /// time, else the first usable one. Index into <paramref name="devs"/> or -1; <paramref name="note"/> is
    /// the core's sentence when that is not the device asked for / used last time, else "".
    /// </summary>
    public static int DevicePickInitial(PinDeviceInfo[] devs, string? wanted, string? remembered, out string note)
    {
        const int cap = 1024;
        byte* buf = stackalloc byte[cap];
        int i;
        fixed (PinDeviceInfo* p = devs)
        {
            i = pin_device_pick_initial(p, devs.Length, wanted, remembered, buf, (nuint)cap);
        }
        note = Utf8Fixed.Get(buf, cap);
        return i;
    }

    [LibraryImport(Lib)]
    private static partial void pin_device_remember_value(in PinDeviceInfo d, byte* out_, nuint cap);

    /// <summary>What to store as gui.last_device for this device ("" = store nothing; pin_device_remember_value).</summary>
    public static string DeviceRememberValue(in PinDeviceInfo d)
    {
        const int cap = 128;
        byte* buf = stackalloc byte[cap];
        pin_device_remember_value(in d, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    // ---- recent devices (pin_device_recent*) ---------------------------------------

    [LibraryImport(Lib)]
    private static partial void pin_device_recent_add(in PinDeviceInfo d);

    /// <summary>Puts an opened device first in the core's list of recent devices.</summary>
    public static void DeviceRecentAdd(in PinDeviceInfo d) => pin_device_recent_add(in d);

    [LibraryImport(Lib)]
    private static partial int pin_device_recent(int index, byte* value, nuint valueCap, byte* text, nuint textCap);

    /// <summary>The recent devices, newest first (value for --device, menu text); empty with fewer than two.</summary>
    public static System.Collections.Generic.List<(string Value, string Text)> DeviceRecents()
    {
        const int valueCap = 128;
        const int textCap = 384;
        byte* value = stackalloc byte[valueCap];
        byte* text = stackalloc byte[textCap];
        var list = new System.Collections.Generic.List<(string Value, string Text)>();
        while (pin_device_recent(list.Count, value, (nuint)valueCap, text, (nuint)textCap) != 0)
        {
            list.Add((Utf8Fixed.Get(value, valueCap), Utf8Fixed.Get(text, textCap)));
        }
        return list;
    }

    [LibraryImport(Lib)]
    private static partial nint pin_device_recent_heading();

    public static string DeviceRecentHeading() => PtrToUtf8(pin_device_recent_heading());

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial uint pin_device_holder_pid(string want);

    /// <summary>The process that has this device open, 0 if none. Enumerates: waits for USB.</summary>
    public static uint DeviceHolderPid(string want) => pin_device_holder_pid(want);

    [LibraryImport(Lib)]
    private static partial int pin_device_open_problem(in PinDeviceInfo d, byte* out_, nuint cap);

    /// <summary>The sentence for a failed attempt to open the device, or null when it can be opened.</summary>
    public static string? DeviceOpenProblem(in PinDeviceInfo d)
    {
        const int cap = 256;
        byte* buf = stackalloc byte[cap];
        return pin_device_open_problem(in d, buf, (nuint)cap) != 0 ? Utf8Fixed.Get(buf, cap) : null;
    }

    [LibraryImport(Lib)]
    private static partial nint pin_no_devices_hint();

    /// <summary>The hint shown while no device is found (platform-specific).</summary>
    public static string NoDevicesHint() => PtrToUtf8(pin_no_devices_hint());

    // ---- device labels (pin_device_label*) -----------------------------------------

    /// <summary>PIN_DEVICE_LABEL_MAX: the longest label, in characters.</summary>
    public const int DeviceLabelMax = 40;

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial void pin_device_label(string serial, string id, byte* out_, nuint cap);

    /// <summary>The text after the device's name in lists: its label, else the serial as on the box label (pin_format_serial), else the id.</summary>
    public static string DeviceLabel(string serial, string id)
    {
        const int cap = 256;
        byte* buf = stackalloc byte[cap];
        pin_device_label(serial, id, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial void pin_device_label_default(string serial, string id, byte* out_, nuint cap);

    /// <summary>What the device shows without a label: the serial as on the box label (pin_format_serial), else the id.</summary>
    public static string DeviceLabelDefault(string serial, string id)
    {
        const int cap = 256;
        byte* buf = stackalloc byte[cap];
        pin_device_label_default(serial, id, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial void pin_device_label_clean(string label, byte* out_, nuint cap);

    /// <summary>The label as it would be stored (control characters to spaces, trimmed, cut to the limit).</summary>
    public static string DeviceLabelClean(string label)
    {
        const int cap = 256;
        byte* buf = stackalloc byte[cap];
        pin_device_label_clean(label, buf, (nuint)cap);
        return Utf8Fixed.Get(buf, cap);
    }

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial PinStatus pin_device_label_set(string serial, string id, string label);

    /// <summary>Stores the device's label (cleaned; "" or the serial removes it).</summary>
    public static PinStatus DeviceLabelSet(string serial, string id, string label) => pin_device_label_set(serial, id, label);

    [LibraryImport(Lib)]
    private static partial nint pin_device_label_title();
    [LibraryImport(Lib)]
    private static partial nint pin_device_label_help();

    /// <summary>The relabel dialog's title.</summary>
    public static string DeviceLabelTitle() => PtrToUtf8(pin_device_label_title());
    /// <summary>The explanation above the relabel field.</summary>
    public static string DeviceLabelHelp() => PtrToUtf8(pin_device_label_help());

    [LibraryImport(Lib)]
    private static partial nint pin_device_label_reset_help();

    /// <summary>Tooltip of the button that puts the serial back into the relabel field.</summary>
    public static string DeviceLabelResetHelp() => PtrToUtf8(pin_device_label_reset_help());

    // ---- events -------------------------------------------------------------------

    [LibraryImport(Lib)]
    private static partial int pin_poll_event(SafeHandle s, ref PinEvent out_);
    public static bool PollEvent(SafeHandle s, out PinEvent evt)
    {
        evt = PinEvent.Create();
        return pin_poll_event(s, ref evt) != 0;
    }

    [LibraryImport(Lib, EntryPoint = "pin_poll_event")]
    private static partial int pin_poll_event_raw(nint s, ref PinEvent out_);

    /// <summary>Process-wide log events (no session open yet): s == NULL is documented as valid.</summary>
    public static bool PollProcessEvent(out PinEvent evt)
    {
        evt = PinEvent.Create();
        return pin_poll_event_raw(0, ref evt) != 0;
    }

    [LibraryImport(Lib)]
    private static partial int pin_format_event(in PinEvent e, byte* out_, nuint cap);

    /// <summary>The event as a log line ("Deck: Playing", pin_format_event), or null if it needs none.</summary>
    public static string? FormatEvent(in PinEvent e)
    {
        const int cap = PinLimits.PathMax + 128; // PIN_EVENT_LINE_MAX
        byte* buf = stackalloc byte[cap];
        return pin_format_event(in e, buf, (nuint)cap) != 0 ? Utf8Fixed.Get(buf, cap) : null;
    }

    [LibraryImport(Lib)]
    private static partial void pin_set_log_level(int level);
    public static void SetLogLevel(int level) => pin_set_log_level(level);

    // ---- diagnostics ----------------------------------------------------------------

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial PinStatus pin_log_file_start(string? dir, string? prefix, byte* pathOut, nuint cap);

    /// <summary>Starts the core's log file in %TEMP% (pin_log_file_start); its path, or null.</summary>
    public static string? LogFileStart()
    {
        const int cap = 1024;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        return pin_log_file_start(null, "MarvinCapture", buf, (nuint)cap) == PinStatus.Ok ? Utf8Fixed.Get(buf, cap) : null;
    }

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial void pin_log_file_write(string line);

    /// <summary>A line of ours (not a core log line) for the log file.</summary>
    public static void LogFileWrite(string line) => pin_log_file_write(line);

    [LibraryImport(Lib)]
    private static partial PinStatus pin_log_file_path(byte* outBuf, nuint cap);

    /// <summary>The open log file's path (pin_log_file_path, backslashes), or null when there is none.</summary>
    public static string? LogFilePath()
    {
        const int cap = 2048;
        byte* buf = stackalloc byte[cap];
        buf[0] = 0;
        return pin_log_file_path(buf, (nuint)cap) == PinStatus.Ok ? Utf8Fixed.Get(buf, cap) : null;
    }

    [LibraryImport(Lib)]
    private static partial void pin_ui_heartbeat(int alive);

    /// <summary>From the UI thread's status timer: the core logs when the UI thread stops coming back (pin_ui_heartbeat).</summary>
    public static void UiHeartbeat(bool alive) => pin_ui_heartbeat(alive ? 1 : 0);

    // ---- preview --------------------------------------------------------------------

    [LibraryImport(Lib)]
    private static partial int pin_preview_wait(SafeHandle s, ulong afterSeq, int timeoutMs);
    public static int PreviewWait(SafeHandle s, ulong afterSeq, int timeoutMs) => pin_preview_wait(s, afterSeq, timeoutMs);

    [LibraryImport(Lib)]
    private static partial PinStatus pin_preview_lock(SafeHandle s, ref PinFrame out_);
    public static PinStatus PreviewLock(SafeHandle s, out PinFrame frame)
    {
        frame = PinFrame.Create();
        return pin_preview_lock(s, ref frame);
    }

    [LibraryImport(Lib)]
    private static partial PinStatus pin_preview_lock_due(SafeHandle s, double now, ref PinFrame out_);
    public static PinStatus PreviewLockDue(SafeHandle s, double now, out PinFrame frame)
    {
        frame = PinFrame.Create();
        return pin_preview_lock_due(s, now, ref frame);
    }

    [LibraryImport(Lib)]
    private static partial int pin_preview_next_time(SafeHandle s, out double t);
    public static bool PreviewNextTime(SafeHandle s, out double t) => pin_preview_next_time(s, out t) != 0;

    [LibraryImport(Lib)]
    private static partial double pin_clock_now();
    public static double ClockNow() => pin_clock_now();

    [LibraryImport(Lib)]
    private static partial void pin_preview_unlock(SafeHandle s);
    public static void PreviewUnlock(SafeHandle s) => pin_preview_unlock(s);

    [LibraryImport(Lib)]
    private static partial void pin_preview_enable(SafeHandle s, int enabled);
    public static void PreviewEnable(SafeHandle s, bool enabled) => pin_preview_enable(s, enabled ? 1 : 0);

    [LibraryImport(Lib)]
    private static partial void pin_set_aspect(SafeHandle s, PinAspect aspect);
    public static void SetAspect(SafeHandle s, PinAspect aspect) => pin_set_aspect(s, aspect);

    // The error repair modes and the speeds for slow play: items, texts and rules are the core's (pin_repair_*, pin_slow_speed_*).
    [LibraryImport(Lib)]
    private static partial nint pin_repair_mode_label(int mode);
    public static string RepairModeLabel(PinRepairMode mode) => PtrToUtf8(pin_repair_mode_label((int)mode));

    [LibraryImport(Lib)]
    private static partial nint pin_repair_mode_text(int mode);
    public static string RepairModeText(PinRepairMode mode) => PtrToUtf8(pin_repair_mode_text((int)mode));

    [LibraryImport(Lib)]
    private static partial nint pin_repair_mode_note(PinKind kind, int deckSlowPlay);
    /// <summary>Why only one mode can be chosen (HDV, a deck without slow play), else "".</summary>
    public static string RepairModeNote(PinKind kind, int deckSlowPlay) => PtrToUtf8(pin_repair_mode_note(kind, deckSlowPlay));

    [LibraryImport(Lib)]
    private static partial int pin_repair_mode_allowed(PinKind kind, int mode, int deckSlowPlay);
    public static bool RepairModeAllowed(PinKind kind, PinRepairMode mode, int deckSlowPlay) => pin_repair_mode_allowed(kind, (int)mode, deckSlowPlay) != 0;

    [LibraryImport(Lib)]
    private static partial int pin_repair_mode_effective(PinKind kind, int mode, int deckSlowPlay);
    /// <summary>The mode in effect for the one chosen.</summary>
    public static PinRepairMode RepairModeEffective(PinKind kind, PinRepairMode mode, int deckSlowPlay) =>
        (PinRepairMode)pin_repair_mode_effective(kind, (int)mode, deckSlowPlay);

    [LibraryImport(Lib)]
    private static partial int pin_repair_mode_retries(int mode);
    public static bool RepairModeRetries(PinRepairMode mode) => pin_repair_mode_retries((int)mode) != 0;

    [LibraryImport(Lib)]
    private static partial int pin_repair_mode_slow(int mode);
    public static bool RepairModeSlow(PinRepairMode mode) => pin_repair_mode_slow((int)mode) != 0;

    [LibraryImport(Lib)]
    private static partial int pin_repair_mode_slow_tape(int mode);
    public static bool RepairModeSlowTape(PinRepairMode mode) => pin_repair_mode_slow_tape((int)mode) != 0;

    [LibraryImport(Lib)]
    private static partial void pin_repair_apply(ref PinCaptureOpts o, PinKind kind, int on, int mode, int speed, int deckSlowPlay);
    /// <summary>Into the capture options: Retry, RetrySlow, SlowPlay, SlowPlaySpeed (speed: a SlowSpeedValue).</summary>
    public static void RepairApply(ref PinCaptureOpts o, PinKind kind, bool on, PinRepairMode mode, int speed, int deckSlowPlay) =>
        pin_repair_apply(ref o, kind, on ? 1 : 0, (int)mode, speed, deckSlowPlay);

    [LibraryImport(Lib)]
    private static partial int pin_slow_speed_count();
    public static int SlowSpeedCount() => pin_slow_speed_count();

    [LibraryImport(Lib)]
    private static partial nint pin_slow_speed_label(int item);
    public static string SlowSpeedLabel(int item) => PtrToUtf8(pin_slow_speed_label(item));

    [LibraryImport(Lib)]
    private static partial nint pin_slow_speed_text(int item);
    public static string SlowSpeedText(int item) => PtrToUtf8(pin_slow_speed_text(item));

    [LibraryImport(Lib)]
    private static partial int pin_slow_speed_value(int item);
    public static int SlowSpeedValue(int item) => pin_slow_speed_value(item);

    [LibraryImport(Lib)]
    private static partial int pin_slow_speed_item(int value);
    public static int SlowSpeedItem(int value) => pin_slow_speed_item(value);

    [LibraryImport(Lib)]
    private static partial int pin_slow_speed_allowed(int item, uint missing);
    public static bool SlowSpeedAllowed(int item, uint missing) => pin_slow_speed_allowed(item, missing) != 0;

    [LibraryImport(Lib)]
    private static partial nint pin_stop_minutes_label(int which, int slowPlay);
    /// <summary>The label of "Stop after" (0) or "Stop no signal" (1): the minutes are tape time in slow motion.</summary>
    public static string StopMinutesLabel(int which, bool slowPlay) => PtrToUtf8(pin_stop_minutes_label(which, slowPlay ? 1 : 0));

    [LibraryImport(Lib)]
    private static partial nint pin_stop_minutes_help(int which, int analog);
    /// <summary>The tooltip of "Stop after" (0) or "Stop no signal" (1).</summary>
    public static string StopMinutesHelp(int which, bool analog) => PtrToUtf8(pin_stop_minutes_help(which, analog ? 1 : 0));

    [LibraryImport(Lib)]
    private static partial void pin_fit_rect(int darNum, int darDen, int w, int h, out int x, out int y, out int rw, out int rh);
    public static void FitRect(int darNum, int darDen, int w, int h, out int x, out int y, out int rw, out int rh) =>
        pin_fit_rect(darNum, darDen, w, h, out x, out y, out rw, out rh);

    [LibraryImport(Lib)]
    private static partial void pin_yuv_to_rgb_matrix(PinMatrix m, int fullRange, float* out_);

    public static float[] YuvToRgbMatrix(PinMatrix m, bool fullRange)
    {
        var result = new float[12];
        fixed (float* p = result)
        {
            pin_yuv_to_rgb_matrix(m, fullRange ? 1 : 0, p);
        }
        return result;
    }

    // ---- audio monitoring -------------------------------------------------------------

    [LibraryImport(Lib)]
    private static partial void pin_monitor_enable(SafeHandle s, int enabled);
    public static void MonitorEnable(SafeHandle s, bool enabled) => pin_monitor_enable(s, enabled ? 1 : 0);

    [LibraryImport(Lib)]
    private static partial int pin_monitor_read(SafeHandle s, short* out_, int maxFrames);

    public static int MonitorRead(SafeHandle s, short[] buffer, int maxFrames)
    {
        fixed (short* p = buffer)
        {
            return pin_monitor_read(s, p, maxFrames);
        }
    }

    [LibraryImport(Lib)]
    private static partial int pin_monitor_available(SafeHandle s);
    public static int MonitorAvailable(SafeHandle s) => pin_monitor_available(s);

    // ---- settings ---------------------------------------------------------------------

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial PinStatus pin_settings_get(string key, byte* out_, nuint cap);

    public static string SettingsGet(string key, string fallback = "")
    {
        const int cap = 1024;
        byte* buf = stackalloc byte[cap];
        var status = pin_settings_get(key, buf, (nuint)cap);
        return status == PinStatus.Ok ? Utf8Fixed.Get(buf, cap) : fallback;
    }

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial PinStatus pin_settings_set(string key, string value);
    public static PinStatus SettingsSet(string key, string value) => pin_settings_set(key, value);

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial PinStatus pin_device_settings_key(string serial, string id, string? key, byte* out_, nuint cap);

    /// <summary>"dev_&lt;ID&gt;." prefix for this unit's own settings (core: pin_device_settings_key); null if no usable ID.</summary>
    public static string? DeviceSettingsPrefix(string serial, string id)
    {
        const int cap = 256;
        byte* buf = stackalloc byte[cap];
        return pin_device_settings_key(serial, id, null, buf, (nuint)cap) == PinStatus.Ok ? Utf8Fixed.Get(buf, cap) : null;
    }

    // ---- command line: settings + actions (pin_script_*) ------------------------------

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial PinStatus pin_script_parse(int argc, string[] argv, out nint script, byte* err, nuint errCap);

    [LibraryImport(Lib, EntryPoint = "pin_script_free")]
    internal static partial void pin_script_free_raw(nint script);

    [LibraryImport(Lib)]
    private static partial nint pin_script_help();
    public static string ScriptHelp() => PtrToUtf8(pin_script_help());

    /// <summary>Parses the command line (WITHOUT the program name).</summary>
    public static PinStatus ScriptParse(string[] argv, out PinScriptHandle? script, out string error)
    {
        const int cap = 512;
        byte* buf = stackalloc byte[cap];
        var status = pin_script_parse(argv.Length, argv, out nint raw, buf, (nuint)cap);
        script = (status == PinStatus.Ok && raw != 0) ? new PinScriptHandle(raw) : null;
        error = status == PinStatus.Ok ? string.Empty : Utf8Fixed.Get(buf, cap);
        return status;
    }

    [LibraryImport(Lib)]
    private static partial int pin_script_help_requested(SafeHandle script);
    public static bool ScriptHelpRequested(SafeHandle script) => pin_script_help_requested(script) != 0;

    [LibraryImport(Lib)]
    private static partial nint pin_script_device(SafeHandle script);
    /// <summary>-d / --device value, or "" when none was given.</summary>
    public static string ScriptDevice(SafeHandle script) => PtrToUtf8(pin_script_device(script));

    [LibraryImport(Lib)]
    private static partial int pin_script_debug(SafeHandle script);
    /// <summary>--debug was given.</summary>
    public static bool ScriptDebug(SafeHandle script) => pin_script_debug(script) != 0;

    [LibraryImport(Lib)]
    private static partial int pin_script_exit_when_done(SafeHandle script);
    /// <summary>--exit-when-done was given.</summary>
    public static bool ScriptExitWhenDone(SafeHandle script) => pin_script_exit_when_done(script) != 0;

    [LibraryImport(Lib)]
    private static partial int pin_script_needs_session(SafeHandle script);
    public static bool ScriptNeedsSession(SafeHandle script) => pin_script_needs_session(script) != 0;

    [LibraryImport(Lib)]
    private static partial PinStatus pin_script_settings(SafeHandle script, ref PinScriptSettings out_);
    public static PinScriptSettings ScriptSettings(SafeHandle script)
    {
        var st = PinScriptSettings.Create();
        pin_script_settings(script, ref st);
        return st;
    }

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    private static partial void pin_set_replay_file(string path);
    /// <summary>Makes a recording show up as a "replay:&lt;name&gt;" device (pin_set_replay_file).</summary>
    public static void SetReplayFile(string path) => pin_set_replay_file(path);

    [LibraryImport(Lib)]
    private static partial PinStatus pin_script_run(SafeHandle s, SafeHandle script);
    public static PinStatus ScriptRun(SafeHandle s, SafeHandle script) => pin_script_run(s, script);
}
