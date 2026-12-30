using CommunityToolkit.Mvvm.ComponentModel;
using PinnacleCapture.Interop;

namespace PinnacleCapture.ViewModels;

/// <summary>
/// The format settings the user chose: deinterlace and quality per input kind (analog, DV; HDV
/// shares the DV ones), PCM audio (0 / 1, HDV MOV and MKV each its own) and the timecode (0 / 1). -1 = the format's own default
/// (marvin_format_options).
/// Stored per device by MainViewModel under the Android app's keys: gui.deinterlace_analog / _dv,
/// gui.quality_analog / _dv, gui.pcm_audio (MOV), gui.pcm_audio_mkv, gui.timecode_track.
/// </summary>
public sealed partial class FormatChoices : ObservableObject
{
    [ObservableProperty] private int _deinterlaceAnalog = -1;
    [ObservableProperty] private int _deinterlaceDv = -1;
    [ObservableProperty] private int _qualityAnalog = -1;
    [ObservableProperty] private int _qualityDv = -1;
    [ObservableProperty] private int _pcmAudio = -1;
    [ObservableProperty] private int _pcmAudioMkv = -1;
    [ObservableProperty] private int _timecodeTrack = -1;

    public int PcmAudioFor(MarvinFormat? f) => f == MarvinFormat.HdvMkv ? PcmAudioMkv : PcmAudio;

    public void SetPcmAudio(MarvinFormat? f, int value)
    {
        if (f == MarvinFormat.HdvMkv)
        {
            PcmAudioMkv = value;
        }
        else
        {
            PcmAudio = value;
        }
    }

    public int DeinterlaceFor(bool analog) => analog ? DeinterlaceAnalog : DeinterlaceDv;
    public int QualityFor(bool analog) => analog ? QualityAnalog : QualityDv;

    public void SetDeinterlace(bool analog, int value)
    {
        if (analog)
        {
            DeinterlaceAnalog = value;
        }
        else
        {
            DeinterlaceDv = value;
        }
    }

    public void SetQuality(bool analog, int value)
    {
        if (analog)
        {
            QualityAnalog = value;
        }
        else
        {
            QualityDv = value;
        }
    }
}

/// <summary>
/// The settings of one output format, behind the gear next to its drop-down (FormatOptionsView in
/// a Flyout): everything comes from marvin_format_options() for the selected format (which parts
/// apply, labels, range, defaults, help texts), the warning next to the drop-down from
/// marvin_format_warning(), the data rate line from marvin_format_quality_hint(). The values live in
/// <see cref="FormatChoices"/>; this presents them for one drop-down.
/// </summary>
public sealed partial class FormatOptionsViewModel : ObservableObject
{
    private readonly FormatChoices _choices;
    private readonly bool _analog;  // analog's choices, or DV's (DV and HDV share them)
    private MarvinFormat? _format;
    private bool _is60Hz;
    private bool _applying;         // values set from the choices, not by the user

    public FormatOptionsViewModel(FormatChoices choices, bool analog)
    {
        _choices = choices;
        _analog = analog;
        _choices.PropertyChanged += (_, _) => Load();
    }

    /// <summary>The format whose settings are shown (the drop-down's selection), or null.</summary>
    public MarvinFormat? Format
    {
        get => _format;
        set
        {
            if (_format != value)
            {
                _format = value;
                Load();
            }
        }
    }

    /// <summary>The signal's video standard (status is_60hz), for the data rate line.</summary>
    public bool Is60Hz
    {
        get => _is60Hz;
        set
        {
            if (_is60Hz != value)
            {
                _is60Hz = value;
                UpdateHint();
            }
        }
    }

    /// <summary>False while capturing: the settings apply at capture start.</summary>
    [ObservableProperty] private bool _isEditable = true;

    /// <summary>The format has at least one setting of its own (deinterlace, quality, PCM audio, timecode track).</summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(HasSettings))]
    private bool _hasAny;
    [ObservableProperty] private bool _hasDeinterlace;
    [ObservableProperty] private bool _hasQuality;

    /// <summary>The gear has something to show: the format's settings or the display aspect ratio (else it is disabled).</summary>
    public bool HasSettings => HasAny || AspectEnabled;

    // ---- display aspect ratio (MarvinAspect order: Auto, 4:3, 16:9). The value is the owner's (the kind's
    // tab or the analog panel), which keeps it in step with SyncAspect and takes the user's choice
    // through AspectChosen.

    /// <summary>The format stores an aspect: the choice shows (else it is hidden; Auto applies).</summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(HasSettings))]
    private bool _aspectEnabled;
    [ObservableProperty] private string _aspectHelp = "";
    [ObservableProperty] private int _aspectIndex;
    private bool _aspectSync;

    /// <summary>The user picked another aspect.</summary>
    public System.Action<int>? AspectChosen { get; set; }

    partial void OnAspectIndexChanged(int value)
    {
        if (!_aspectSync && value >= 0)
        {
            AspectChosen?.Invoke(value);
        }
    }

    /// <summary>Shows the owner's aspect choice, whether the format stores one, and the core's help for it.</summary>
    public void SyncAspect(int index, bool enabled, string help)
    {
        _aspectSync = true;
        try
        {
            AspectIndex = index;
            AspectEnabled = enabled;
            AspectHelp = help;
        }
        finally
        {
            _aspectSync = false;
        }
    }

    /// <summary>marvin_format_warning(): shown next to the drop-down while the format is selected.</summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(HasWarning), nameof(HasNote), nameof(HasLineNote))]
    private string _warning = "";
    public bool HasWarning => Warning.Length > 0;

    /// <summary>What to know about this format, or "": under the drop-down (HDV: what happens to damaged
    /// frames), or in the settings panel for a format whose warning is under the drop-down.</summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(HasNote), nameof(HasLineNote))]
    private string _note = "";
    public bool HasNote => Note.Length > 0 && HasWarning;
    public bool HasLineNote => Note.Length > 0 && !HasWarning;

    // ---- PCM audio (HDV MOV / MKV), timecode (MOV, HDV MKV): a check box each

    [ObservableProperty] private bool _hasPcmAudio;
    [ObservableProperty] private string _pcmAudioLabel = "";
    [ObservableProperty] private string _pcmAudioHelp = "";
    [ObservableProperty] private bool _pcmAudio;
    [ObservableProperty] private bool _hasTimecodeTrack;
    [ObservableProperty] private string _timecodeTrackLabel = "";
    [ObservableProperty] private string _timecodeTrackHelp = "";
    [ObservableProperty] private bool _timecodeTrack;

    partial void OnPcmAudioChanged(bool value)
    {
        if (!_applying && HasPcmAudio)
        {
            _choices.SetPcmAudio(_format, value ? 1 : 0);
        }
    }

    partial void OnTimecodeTrackChanged(bool value)
    {
        if (!_applying && HasTimecodeTrack)
        {
            _choices.TimecodeTrack = value ? 1 : 0;
        }
    }

    // ---- deinterlace (two choices in MarvinDeinterlace order)

    [ObservableProperty] private string _deinterlaceLabel = "";
    [ObservableProperty] private string _keepFieldsLabel = "";
    [ObservableProperty] private string _doubleRateLabel = "";
    [ObservableProperty] private string _keepFieldsHelp = "";
    [ObservableProperty] private string _doubleRateHelp = "";

    /// <summary>The RadioButtons selection: a MarvinDeinterlace.</summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(KeepFieldsChosen), nameof(DoubleRateChosen))]
    private int _deinterlaceIndex = -1;

    /// <summary>"Keep fields" is chosen: its help is shown as a warning (interlaced video loses quality).</summary>
    public bool KeepFieldsChosen => DeinterlaceIndex == (int)MarvinDeinterlace.KeepFields;
    public bool DoubleRateChosen => DeinterlaceIndex == (int)MarvinDeinterlace.DoubleRate;

    partial void OnDeinterlaceIndexChanged(int value)
    {
        UpdateHint();
        if (_applying || !HasDeinterlace || value < 0)
        {
            return;
        }
        _choices.SetDeinterlace(_analog, value);
    }

    // ---- quality (a slider from QualityMin to QualityMax, lower is better)

    [ObservableProperty] private string _qualityLabel = "";
    [ObservableProperty] private string _qualityHeader = "";
    [ObservableProperty] private string _qualityLowLabel = "";
    [ObservableProperty] private string _qualityHighLabel = "";
    [ObservableProperty] private string _qualityHelp = "";
    [ObservableProperty] private string _qualityHint = "";
    [ObservableProperty] private double _qualityMin;
    [ObservableProperty] private double _qualityMax = 100;   // the Slider's own default until a format says
    [ObservableProperty] private double _quality;

    partial void OnQualityChanged(double value)
    {
        QualityHeader = QualityLabel.Length > 0 ? $"{QualityLabel}: {QualityValue}" : "";
        UpdateHint();
        if (_applying || !HasQuality)
        {
            return;
        }
        _choices.SetQuality(_analog, QualityValue);
    }

    private int QualityValue => (int)Math.Round(Quality);

    // ----

    /// <summary>Re-reads the format's settings from the core and shows the stored choices (or the defaults).</summary>
    private void Load()
    {
        _applying = true;
        try
        {
            MarvinFormatOptions o = MarvinFormatOptions.Create();
            bool ok = _format is MarvinFormat f && Native.FormatOptions(f, out o) == MarvinStatus.Ok;
            Warning = _format is MarvinFormat w ? Native.FormatWarning(w) : "";
            HasDeinterlace = ok && o.HasDeinterlace != 0;
            HasQuality = ok && o.HasQuality != 0;
            HasPcmAudio = ok && o.HasPcmAudio != 0;
            HasTimecodeTrack = ok && o.HasTimecodeTrack != 0;
            HasAny = HasDeinterlace || HasQuality || HasPcmAudio || HasTimecodeTrack;
            Note = ok ? o.Note : "";
            if (ok)
            {
                PcmAudioLabel = o.PcmAudioLabel;
                PcmAudioHelp = o.PcmAudioHelp;
                int pcm = _choices.PcmAudioFor(_format);
                PcmAudio = (pcm < 0 ? o.PcmAudioDefault : pcm) != 0;
                TimecodeTrackLabel = o.TimecodeTrackLabel;
                TimecodeTrackHelp = o.TimecodeTrackHelp;
                TimecodeTrack = (_choices.TimecodeTrack < 0 ? o.TimecodeTrackDefault : _choices.TimecodeTrack) != 0;

                DeinterlaceLabel = o.DeinterlaceLabel;
                KeepFieldsLabel = o.DeinterlaceKeepLabel;
                DoubleRateLabel = o.DeinterlaceDoubleLabel;
                KeepFieldsHelp = o.DeinterlaceKeepHelp;
                DoubleRateHelp = o.DeinterlaceDoubleHelp;
                int d = _choices.DeinterlaceFor(_analog);
                DeinterlaceIndex = d == (int)MarvinDeinterlace.KeepFields || d == (int)MarvinDeinterlace.DoubleRate
                    ? d : o.DeinterlaceDefault;

                QualityLabel = o.QualityLabel;
                QualityLowLabel = o.QualityLowLabel;
                QualityHighLabel = o.QualityHighLabel;
                QualityHelp = o.QualityHelp;
                QualityMin = o.QualityMin;
                QualityMax = Math.Max(o.QualityMin, o.QualityMax);
                int q = _choices.QualityFor(_analog);
                Quality = q < 0 ? o.QualityDefault : Math.Max(o.QualityMin, Math.Min(q, o.QualityMax));
                QualityHeader = $"{QualityLabel}: {QualityValue}";
            }
        }
        finally
        {
            _applying = false;
        }
        UpdateHint();
    }

    private void UpdateHint()
    {
        QualityHint = HasQuality && _format is MarvinFormat f
            ? Native.FormatQualityHint(f, QualityValue, DeinterlaceIndex, _is60Hz)
            : "";
    }
}
