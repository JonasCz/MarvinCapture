using System.Collections.ObjectModel;
using CommunityToolkit.Mvvm.ComponentModel;
using PinnacleCapture.Interop;

namespace PinnacleCapture.ViewModels;

/// <summary>
/// Bindable wrapper around marvin_format_info_t. XAML bindings need a
/// reference type with plain properties; the raw struct (with fixed
/// buffers) stays inside.
/// </summary>
public sealed partial class FormatItem
{
    public MarvinFormatInfo Info { get; }
    public MarvinFormat Format => Info.Format;
    public string Label { get; }
    public string Extension { get; }
    public bool SupportsTitle => Info.SupportsTitle != 0;
    public bool SupportsSceneSplit => Info.SupportsSceneSplit != 0;
    public bool SupportsRetry => Info.SupportsRetry != 0;
    public bool IsDefault => Info.IsDefault != 0;
    /// <summary>The file stores a display aspect (raw .dv / .m2t do not: players take it from the video).</summary>
    public bool SupportsAspect => Info.SupportsAspect != 0;
    /// <summary>The format always splits into scenes (HDV MOV / MKV): the option is checked and disabled.</summary>
    public bool SceneSplitForced => Info.SceneSplitForced != 0;

    public FormatItem(MarvinFormatInfo info)
    {
        Info = info;
        Label = info.Label;
        Extension = info.Extension;
    }

    public override string ToString() => Label;
}

/// <summary>
/// One tab of the "Settings for: DV | HDV" TabView: format (with its settings behind the
/// gear, <see cref="FormatOptions"/>), aspect (disabled for a format that stores none), scene
/// split, the two stops and the error repair (check box; mode, retry settings and slow play speed behind
/// the gear, each tab its own). Modes, texts and rules come from the core (marvin_repair_*, marvin_slow_speed_*).
/// </summary>
public sealed partial class KindSettingsViewModel : ObservableObject
{
    public MarvinKind Kind { get; }
    public string TabHeader { get; }

    public ObservableCollection<FormatItem> Formats { get; } = new();

    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(SplitEnabled), nameof(RepairEnabled),
                              nameof(AspectEnabled), nameof(EffectiveAspect), nameof(AspectHelp),
                              nameof(SplitForced), nameof(SplitChecked), nameof(SplitHelp))]
    private FormatItem? _selectedFormat;

    partial void OnSelectedFormatChanged(FormatItem? value)
    {
        FormatOptions.Format = value?.Format;
        SyncAspect();
    }

    partial void OnAspectIndexChanged(int value) => SyncAspect();

    /// <summary>Shows this kind's aspect in the format settings (the gear's flyout).</summary>
    private void SyncAspect() => FormatOptions?.SyncAspect(AspectIndex, AspectEnabled, AspectHelp);

    /// <summary>The selected format's settings (display aspect ratio, deinterlace, quality), behind the gear next to the drop-down.</summary>
    public FormatOptionsViewModel FormatOptions { get; }

    /// <summary>A saved or command-line format that the list may not have yet: the H.264 / HEVC
    /// entries only appear once the encoder probe is done (<see cref="RefreshFormats"/>).</summary>
    private MarvinFormat? _wantedFormat;

    /// <summary>The user's choice; kept (and saved) while a format that always splits shows the option checked.</summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(SplitChecked))]
    private bool _splitIntoScenes = true;
    [ObservableProperty]
    private double _idleStopMinutes = 5;

    [ObservableProperty]
    private double _maxDurationMinutes;

    /// <summary>"DV error repair" / "HDV error repair": what <see cref="RepairMode"/> says is on.</summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(StopAfterLabel), nameof(StopNoSignalLabel))]
    private bool _repairOn;

    /// <summary>The mode the user chose, kept while the deck cannot; <see cref="EffectiveRepairMode"/> applies.</summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(EffectiveRepairMode), nameof(RepairModeIndex), nameof(RepairText), nameof(RepairRetries),
                              nameof(RepairSlow), nameof(StopAfterLabel), nameof(StopNoSignalLabel))]
    private MarvinRepairMode _repairMode;

    /// <summary>The speed for slow play the user chose (Native.SlowSpeedValue; 0 = Auto), kept while the deck does not have it.</summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(SlowSpeedIndex), nameof(SlowSpeedText))]
    private int _slowSpeed;

    /// <summary>The status' DeckSlowPlay: 1 the deck has it, 0 not, -1 not known.</summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(EffectiveRepairMode), nameof(RepairModeIndex), nameof(RepairText), nameof(RepairRetries),
                              nameof(RepairSlow), nameof(RepairNote), nameof(HasRepairNote), nameof(StopAfterLabel), nameof(StopNoSignalLabel))]
    private int _deckSlowPlay = -1;

    /// <summary>The status' DeckSpeedMissing: the playback speeds the deck does not have.</summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(SlowSpeedIndex), nameof(SlowSpeedText))]
    private uint _deckSpeedMissing;

    /// <summary>The items of "Speed to use for slow play", a line each: with the deck's speeds as far as they are known.</summary>
    [ObservableProperty]
    private string _slowSpeedLabels = string.Join('\n', Enumerable.Range(0, Native.SlowSpeedCount()).Select(Native.SlowSpeedLabel));

    /// <summary>"DV error repair" / "HDV error repair".</summary>
    public string RepairLabel => $"{TabHeader} error repair";
    public string RepairModeHeader => $"{RepairLabel} mode";

    public MarvinRepairMode EffectiveRepairMode => Native.RepairModeEffective(Kind, RepairMode, DeckSlowPlay);

    /// <summary>The modes in the drop-down: the first <see cref="RepairModeCount"/> of the core's (HDV: only "Retry errors").</summary>
    public int RepairModeCount => Kind == MarvinKind.Hdv ? 1 : (int)MarvinRepairMode.Count;
    public bool HasRepairModes => RepairModeCount > 1;
    public bool RepairModeAllowed(int mode) => Native.RepairModeAllowed(Kind, (MarvinRepairMode)mode, DeckSlowPlay);

    /// <summary>The drop-down: shows what applies, takes only what can be chosen.</summary>
    public int RepairModeIndex
    {
        get => (int)EffectiveRepairMode;
        set
        {
            if (value != RepairModeIndex && RepairModeAllowed(value))
            {
                RepairMode = (MarvinRepairMode)value;
            }
        }
    }

    public string RepairText => Native.RepairModeText(Kind, EffectiveRepairMode);
    public string RepairNote => Native.RepairModeNote(Kind, DeckSlowPlay);
    public bool HasRepairNote => RepairNote.Length > 0;
    /// <summary>Which settings belong to the mode: those of the retry, the speed for slow play.</summary>
    public bool RepairRetries => Native.RepairModeRetries(EffectiveRepairMode);
    public bool RepairSlow => Native.RepairModeSlow(EffectiveRepairMode);

    public bool SlowSpeedAllowed(int item) => Native.SlowSpeedAllowed(item, DeckSpeedMissing);

    /// <summary>"Speed to use for slow play": the item, Auto (0) while the deck does not have the speed chosen.</summary>
    public int SlowSpeedIndex
    {
        get
        {
            int item = Native.SlowSpeedItem(SlowSpeed);
            return SlowSpeedAllowed(item) ? item : 0;
        }
        set
        {
            if (value >= 0 && value != SlowSpeedIndex && SlowSpeedAllowed(value))
            {
                SlowSpeed = Native.SlowSpeedValue(value);
            }
        }
    }

    public string SlowSpeedText => Native.SlowSpeedText(SlowSpeedIndex);

    /// <summary>The whole tape will play slowly: the minutes of the two stops are tape time.</summary>
    private bool SlowTape => RepairOn && Native.RepairModeSlowTape(EffectiveRepairMode);
    public string StopAfterLabel => Native.StopMinutesLabel(0, SlowTape);
    public string StopNoSignalLabel => Native.StopMinutesLabel(1, SlowTape);
    public string StopAfterHelp => Native.StopMinutesHelp(0, analog: false);
    public string StopNoSignalHelp => Native.StopMinutesHelp(1, analog: false);

    /// <summary>How the retry works (attempts, ignored damage): this tab's own.</summary>
    public RetryOptionsViewModel RetryOptions { get; } = new();

    /// <summary>The check box is enabled for a DV / HDV format (all of them can be repaired).</summary>
    public bool RepairEnabled => SelectedFormat?.SupportsRetry ?? false;

    /// <summary>Into the capture options. The retry winds the deck: only with <paramref name="startDeck"/>.</summary>
    public void ApplyRepair(ref MarvinCaptureOpts o, bool startDeck)
    {
        RetryOptions.ApplyTo(ref o);
        Native.RepairApply(ref o, Kind, RepairOn && RepairEnabled, RepairMode, Native.SlowSpeedValue(SlowSpeedIndex), DeckSlowPlay);
        if (!startDeck)
        {
            o.Retry = 0; // (the core then leaves out RetrySlow too)
        }
    }

    /// <summary>Aspect override for this kind (MarvinAspect order: Auto, 4:3, 16:9): the user's choice, kept
    /// (and saved) while the drop-down is disabled, so it comes back with a format that stores an aspect.</summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(EffectiveAspect))]
    private int _aspectIndex;

    /// <summary>The drop-down is enabled only for a format that stores an aspect (not raw .dv / .m2t).</summary>
    public bool AspectEnabled => SelectedFormat?.SupportsAspect ?? false;

    /// <summary>The aspect this kind's files and its preview use: the choice, or Auto while the
    /// drop-down is disabled (a disabled control never has an effect).</summary>
    public MarvinAspect EffectiveAspect => AspectEnabled ? (MarvinAspect)AspectIndex : MarvinAspect.Auto;

    /// <summary>The drop-down's tooltip, from the core: what it does for the selected format, or why it is disabled.</summary>
    public string AspectHelp => SelectedFormat is null ? "" : Native.FormatAspectHelp(SelectedFormat.Format);

    /// <summary>The selected format always splits into scenes (the core's marvin_format_info_t.scene_split_forced).</summary>
    public bool SplitForced => SelectedFormat?.SceneSplitForced ?? false;

    /// <summary>What the check box shows: checked while the format forces it, else the user's choice.</summary>
    public bool SplitChecked
    {
        get => SplitForced || SplitIntoScenes;
        set
        {
            if (!SplitForced)
            {
                SplitIntoScenes = value;
            }
        }
    }

    /// <summary>The check box is enabled for a format with scene split that does not force it.</summary>
    public bool SplitEnabled => (SelectedFormat?.SupportsSceneSplit ?? false) && !SplitForced;

    /// <summary>The format drop-down's tooltip, from the core (AVI / MOV need a clean finish; HDV: MOV / MKV are not truly lossless);
    /// null for none, so no empty tooltip shows.</summary>
    public object? FormatHelp
    {
        get
        {
            var t = Native.FormatKindHelp(Kind);
            return string.IsNullOrEmpty(t) ? null : t;
        }
    }

    /// <summary>The check box's tooltip, from the core: what it does, or why it is always on.</summary>
    public string SplitHelp => SelectedFormat is null ? "" : Native.FormatSceneSplitHelp(SelectedFormat.Format);

    public string SettingsPrefix => Kind == MarvinKind.Dv ? "dv" : "hdv";

    /// <summary>The list stays empty until <see cref="RefreshFormats"/>: marvin_formats() would run the
    /// encoder probe on the UI thread.</summary>
    public KindSettingsViewModel(MarvinKind kind, string tabHeader, FormatChoices choices)
    {
        Kind = kind;
        TabHeader = tabHeader;
        FormatOptions = new FormatOptionsViewModel(choices, analog: false) // DV and HDV share the DV choices
        {
            AspectChosen = v => AspectIndex = v,   // the display aspect ratio, in the format's settings
        };
        SyncAspect();
    }

    /// <summary>(Re)fills the format list (after the encoder probe), keeping the selection or the
    /// wanted format if the list has it, else the kind's default.</summary>
    public void RefreshFormats()
    {
        var keep = SelectedFormat?.Format ?? _wantedFormat;
        Formats.Clear(); // the ComboBox may push a null selection meanwhile
        foreach (var f in Native.Formats(Kind))
        {
            Formats.Add(new FormatItem(f));
        }
        SelectedFormat = Formats.FirstOrDefault(f => f.Format == keep) ?? PickDefault();
    }

    private FormatItem? PickDefault()
    {
        foreach (var f in Formats)
        {
            if (f.IsDefault)
            {
                return f;
            }
        }
        return Formats.Count > 0 ? Formats[0] : null;
    }

    public void ApplyFormat(MarvinFormat format)
    {
        _wantedFormat = format;
        foreach (var f in Formats)
        {
            if (f.Format == format)
            {
                SelectedFormat = f;
                return;
            }
        }
    }
}
