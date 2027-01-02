using CommunityToolkit.Mvvm.ComponentModel;
using PinnacleCapture.Interop;

namespace PinnacleCapture.ViewModels;

/// <summary>
/// The retry of bad sections, in the error repair settings of a tab (DV and HDV have their own):
/// attempts per section and the seconds at the start of a capture whose damage is not
/// re-read. Everything else (how far to wind, how, the preroll, where held tape is kept, what damage
/// counts) is automatic in the core; the CLI can still set it. Ranges, defaults and help texts come
/// from the core (marvin_retry_setting_range / _help); stored per device by MainViewModel
/// (gui.retry_tries_dv, gui.retry_ignore_dv, the same with _hdv).
/// </summary>
public sealed partial class RetryOptionsViewModel : ObservableObject
{
    public RetryOptionsViewModel()
    {
        (IgnoreMin, IgnoreMax, _) = Native.RetrySettingRange(Native.RetrySetting.IgnoreStartSeconds);
        _attemptsIndex = Native.RetryAttemptsItem(0);
        _ignoreStartSeconds = Native.RetrySettingRange(Native.RetrySetting.IgnoreStartSeconds).Default;
    }

    public int IgnoreMin { get; }
    public int IgnoreMax { get; }

    /// <summary>The item of the "Attempts per section" drop-down (marvin_retry_attempts_label()).</summary>
    [ObservableProperty] private int _attemptsIndex;
    /// <summary>Its value: what is stored and goes into the capture options.</summary>
    public int Attempts
    {
        get => Native.RetryAttemptsValue(AttemptsIndex);
        set => AttemptsIndex = Native.RetryAttemptsItem(value);
    }

    /// <summary>Damage in the first this many seconds of a capture is not re-read (0 = off).</summary>
    [ObservableProperty] private double _ignoreStartSeconds;

    /// <summary>False while capturing: the settings apply at capture start.</summary>
    [ObservableProperty] private bool _isEditable = true;

    public string AttemptsHelp => Native.RetrySettingHelp(Native.RetrySetting.Attempts);
    public string IgnoreStartHelp => Native.RetrySettingHelp(Native.RetrySetting.IgnoreStartSeconds);

    private static int Whole(double v, int fallback) => double.IsNaN(v) ? fallback : (int)Math.Round(v);

    /// <summary>Into the capture options (the core clamps what is out of range; 0 = automatic).</summary>
    public void ApplyTo(ref MarvinCaptureOpts o)
    {
        o.RetryAttempts = Attempts;
        o.RetryIgnoreS = Whole(IgnoreStartSeconds, 0);
        o.RetryWindowS = 0;
        o.RetryPrerollS = 0;
        o.RetryTrigger = (int)MarvinRetryOn.AnyDamage;
        o.RetryMode = (int)MarvinRetryMode.Auto;
        o.RetryWind = (int)MarvinRetryBack.Auto;
        o.RetryStorage = (int)MarvinRetryStorage.Auto;
    }
}
