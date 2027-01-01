using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Globalization;
using System.Linq;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using PinnacleCapture.Interop;
using PinnacleCapture.Services;

namespace PinnacleCapture.ViewModels;

/// <summary>An entry of the video standard or decoder drop-down: its text and whether it can be chosen
/// depend on the other one (the core's, marvin_format_std_item / marvin_format_decoder_item).</summary>
public abstract partial class NotedItem : ObservableObject
{
    [ObservableProperty] private string _name = "";
    [ObservableProperty] private bool _isEnabled = true;
    public override string ToString() => Name;
}

public sealed partial class StdItem(MarvinStd std) : NotedItem
{
    public MarvinStd Std { get; } = std;
}

public sealed partial class DecoderItem(int value) : NotedItem
{
    public int Value { get; } = value;
}

/// <summary>
/// The whole window's state. All engine access goes through Interop.Native;
/// nothing here touches XAML types, so it could be driven headless.
///
/// Update model: MainWindow runs one DispatcherQueueTimer at 100 ms that
/// calls <see cref="Tick"/>, which snapshots marvin_get_status and drains
/// marvin_poll_event. There is no other polling.
/// </summary>
public sealed partial class MainViewModel : ObservableObject, IDisposable
{
    // ================================================================== devices

    public ObservableCollection<DeviceItemViewModel> Devices { get; } = new();

    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(HasSelectedDevice), nameof(DeviceComboHeight))]
    private DeviceItemViewModel? _selectedDevice;

    // The Windows power plan warning (the core decides: marvin_perf_check). Closing it hides it until
    // the plan has been fine once and is bad again.
    [ObservableProperty]
    private bool _powerPlanWarningOpen;

    private bool _powerPlanDismissed;

    public string PowerPlanWarningText => Native.PerfText(Native.PerfPowerPlan);

    public void RefreshPerfWarnings()
    {
        bool bad = (Native.PerfCheck() & Native.PerfPowerPlan) != 0;
        if (!bad)
        {
            _powerPlanDismissed = false;
        }
        PowerPlanWarningOpen = bad && !_powerPlanDismissed;
    }

    public void DismissPowerPlanWarning()
    {
        _powerPlanDismissed = true;
        PowerPlanWarningOpen = false;
    }

    /// <summary>The picker's fixed height: one caption line more for a device behind a USB hub.</summary>
    public double DeviceComboHeight => SelectedDevice is { IsBehindHub: true } ? 72 : 56;

    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(DeviceSelectEnabled))]
    private bool _noDevices = true;

    /// <summary>The device picker: fixed while capturing, and disabled outright when there is nothing to pick.</summary>
    public bool DeviceSelectEnabled => !IsCapturing && !NoDevices;

    public bool HasSelectedDevice => SelectedDevice is not null;

    /// <summary>The core's (platform-specific) hint shown while no device is found.</summary>
    public string NoDevicesHint { get; } = Native.NoDevicesHint();

    private string? _openedDeviceId;

    /// <summary>True from capture start until the core reports READY again (includes STOPPING / REWINDING).</summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(IsIdle), nameof(CaptureButtonText), nameof(CaptureButtonGlyph),
                              nameof(PlayAndCaptureEnabled), nameof(CaptureEnabled),
                              nameof(PrimaryDvTitle), nameof(PrimaryDvGlyph), nameof(DeviceSelectEnabled),
                              nameof(ManualCaptureTitle), nameof(ManualCaptureGlyph), nameof(ManualCaptureTip), nameof(DvAutoCaptureTip), nameof(DvAutoStopRed), nameof(DvAutoIdle),
                              nameof(AnalogSubtitle),
                              nameof(DeckRewEnabled), nameof(DeckPlayEnabled), nameof(DeckStopEnabled), nameof(DeckFfEnabled), nameof(DeckSpeedEnabled), nameof(DeckEjectEnabled), nameof(DeckEjectShown), nameof(DvAutoCaptureEnabled))]
    private bool _isCapturing;

    public bool IsIdle => !IsCapturing;

    /// <summary>Tooltips of the analog stop fields.</summary>
    public string AnalogStopAfterHelp => Native.StopMinutesHelp(0, analog: true);
    public string AnalogStopNoSignalHelp => Native.StopMinutesHelp(1, analog: true);

    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(PlayAndCaptureEnabled), nameof(ManualCaptureTip), nameof(CaptureEnabled), nameof(CanStop),
                              nameof(DeckRewEnabled), nameof(DeckPlayEnabled), nameof(DeckStopEnabled), nameof(DeckFfEnabled), nameof(DeckSpeedEnabled), nameof(DeckEjectEnabled), nameof(DeckEjectShown), nameof(DvAutoCaptureEnabled))]
    private MarvinState _sessionState = MarvinState.Closed;

    /// <summary>The core's rule for a capture button (marvin_capture_action_allowed).</summary>
    private bool CaptureAllowed(MarvinCaptureAction action) =>
        Native.CaptureActionAllowed(SessionState, DeckAvailable, action);

    /// <summary>Stop is possible while writing (or while a retry winds back); not while already finalising.</summary>
    public bool CanStop => CaptureAllowed(MarvinCaptureAction.Stop);

    /// <summary>The Capture/Stop button (analog) and the Play-and-capture/Stop button (DV).</summary>
    public bool CaptureEnabled => CaptureAllowed(IsCapturing ? MarvinCaptureAction.Stop : MarvinCaptureAction.StartManual);

    /// <summary>Idle: start a capture without touching the tape. Capturing: stop it and leave the tape alone (always available, however the capture was started).</summary>
    public bool PlayAndCaptureEnabled => IsCapturing
        ? CaptureAllowed(MarvinCaptureAction.Stop)
        : Native.ManualCaptureAllowed(SessionState, DeckAvailable, DeckState, SignalLocked);

    /// <summary>Tooltip of the Manual capture button (always set; a Grid around the button shows it while the button is disabled). Idle and disabled for want of signal: the core's reason.</summary>
    public string ManualCaptureTip
    {
        get
        {
            if (IsCapturing)
            {
                return Native.CaptureActionHelp(MarvinCaptureAction.Stop);
            }
            if (!PlayAndCaptureEnabled)
            {
                string t = Native.ManualCaptureBlockText(DeckAvailable, DeckState, SignalLocked);
                if (t.Length > 0)
                {
                    return t;
                }
            }
            return Native.CaptureActionHelp(MarvinCaptureAction.StartManual);
        }
    }

    /// <summary>True when the running capture was started by "Automatic rewind &amp; capture" (the core stops the deck when it ends).</summary>
    private bool _captureWithDeck;

    /// <summary>The capture has ended and its last file is being finished (an HDV remux can take minutes): the Stop buttons say so (the core's state text) instead of "Stop capture".</summary>
    private bool IsFinishing => SessionState == MarvinState.Stopping;

    public string ManualCaptureTitle => IsFinishing ? SessionStateText : IsCapturing ? "Stop capture" : "Manual capture";
    public string ManualCaptureGlyph => IsCapturing ? "" : ""; // Stop / Download

    /// <summary>False only when the core knows for sure that no camera is on the FireWire bus.</summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(DeckRewEnabled), nameof(DeckPlayEnabled), nameof(DeckStopEnabled), nameof(DeckFfEnabled), nameof(DeckSpeedEnabled), nameof(DeckEjectEnabled), nameof(DeckEjectShown), nameof(DvAutoCaptureEnabled),
                              nameof(PlayAndCaptureEnabled), nameof(ManualCaptureTip))]
    private bool _deckAvailable = true;

    /// <summary>The core's rule for a deck button (marvin_deck_cmd_allowed): idle and READY with a camera and a tape, and not already doing what the button asks.</summary>
    private bool DeckCmdAllowed(MarvinDeckCmd cmd) => Native.DeckCmdAllowed(SessionState, DeckAvailable, DeckState, cmd);

    public bool DeckRewEnabled => DeckCmdAllowed(MarvinDeckCmd.Rew);
    public bool DeckPlayEnabled => DeckCmdAllowed(MarvinDeckCmd.Play);
    public bool DeckStopEnabled => DeckCmdAllowed(MarvinDeckCmd.Stop);
    public bool DeckFfEnabled => DeckCmdAllowed(MarvinDeckCmd.Ff);

    /// <summary>The "..." button with the playback speeds (marvin_deck_speed_button).</summary>
    public bool DeckSpeedEnabled => Native.DeckSpeedButton(SessionState, DeckAvailable, DeckState);

    // the speeds the deck does not have (status deck_speed_missing); read when the menu opens
    private uint _deckSpeedMissing;
    private string[] _deckSpeedLabels = [];

    /// <summary>Item i of the playback speed menu, with the deck's speed where it is known.</summary>
    public string DeckSpeedLabel(int i) => i < _deckSpeedLabels.Length ? _deckSpeedLabels[i] : Native.DeckSpeedLabel(i);

    /// <summary>Whether item i of the playback speed menu can be chosen: not one the deck lacks.</summary>
    public bool DeckSpeedAllowed(int i) =>
        Native.DeckSpeedAllowed(SessionState, DeckAvailable, DeckState, _deckSpeedMissing, i);

    /// <summary>Whether the deck ejects on command (status deck_can_eject: 1 yes, 0 no, -1 not known yet).</summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(DeckEjectEnabled), nameof(DeckEjectShown))]
    private int _deckCanEject = -1;

    /// <summary>The Eject button (marvin_deck_eject_button): only for a deck that can eject.</summary>
    public bool DeckEjectShown => Native.DeckEjectButton(SessionState, DeckAvailable, DeckState, DeckCanEject, out _);
    public bool DeckEjectEnabled
    {
        get
        {
            Native.DeckEjectButton(SessionState, DeckAvailable, DeckState, DeckCanEject, out bool enabled);
            return enabled;
        }
    }

    /// <summary>"Automatic rewind &amp; capture" drives the deck, so it needs a camera. While capturing (however it was started) it stops the capture and the tape.</summary>
    public bool DvAutoCaptureEnabled => CaptureAllowed(IsCapturing ? MarvinCaptureAction.StopTape : MarvinCaptureAction.StartAuto);

    /// <summary>The Auto button is "Stop capture &amp; stop tape" (red) while a capture runs; idle it is the accent Start button.</summary>
    public bool DvAutoStopRed => IsCapturing;
    public bool DvAutoIdle => !DvAutoStopRed;

    public string DvAutoCaptureTip => Native.CaptureActionHelp(IsCapturing ? MarvinCaptureAction.StopTape : MarvinCaptureAction.StartAuto);

    public string PrimaryDvTitle => IsFinishing ? SessionStateText : IsCapturing ? "Stop capture & stop tape" : "Automatic rewind & capture";
    public string PrimaryDvGlyph => IsCapturing ? "\uE71A" : "\uE896"; // Stop / Download

    public string CaptureButtonText => IsFinishing ? SessionStateText : IsCapturing ? "Stop capture" : "Capture";

    partial void OnIsCapturingChanged(bool value)
    {
        // The open device's badge reads "Capturing" while this window records.
        RefreshDevices();
        // The format settings apply at capture start: locked while capturing, like the other options.
        AnalogFormatOptions.IsEditable = DvSettings.FormatOptions.IsEditable = HdvSettings.FormatOptions.IsEditable = !value;
        DvSettings.RetryOptions.IsEditable = HdvSettings.RetryOptions.IsEditable = !value;
    }
    /// <summary>Analog button's second line: what Capture records, or while capturing the stop countdown (none otherwise).</summary>
    public string AnalogSubtitle => IsFinishing ? "" : IsCapturing ? _analogStopLine
        : $"Capture {(SelectedInput == MarvinInput.SVideo ? "S-Video" : "composite")} input to file";

    public string CaptureButtonGlyph => IsCapturing ? "" : ""; // Stop / Download

    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(ManualCaptureTitle), nameof(PrimaryDvTitle), nameof(CaptureButtonText), nameof(AnalogSubtitle))]
    private string _sessionStateText = "No device open";

    // ================================================================== input

    public MarvinSessionHandle? Session { get; private set; }

    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(ActivePanelIndex), nameof(IsDvInput), nameof(AnalogSubtitle))]
    private int _inputIndex; // MarvinInput order: DV, S-Video, Composite

    public MarvinInput SelectedInput => (MarvinInput)InputIndex;
    public bool IsDvInput => SelectedInput == MarvinInput.Dv;

    /// <summary>0 = analog panel, 1 = DV panel (fed to SameHeightSwitchPanel.ActiveIndex).</summary>
    public int ActivePanelIndex => IsDvInput ? 1 : 0;

    // Every change, the RadioButtons' passing -1 included (see below).
    partial void OnInputIndexChanged(int oldValue, int newValue) =>
        Native.LogFileWrite($"gui: input index {oldValue} -> {newValue}" +
                            $" (loading {_loading}, session {(Session is { IsInvalid: false } ? "open" : "none")})");

    partial void OnInputIndexChanged(int value)
    {
        // RadioButtons can report -1 (nothing selected) just before the newly clicked index: not an input.
        if (value < 0)
        {
            return;
        }
        if (Session is { IsInvalid: false } && !_loading)
        {
            Report(Native.SetInput(Session, (MarvinInput)value), "Could not switch the input");
            RefreshControls();
        }
        SaveSetting("gui.last_input", value.ToString(CultureInfo.InvariantCulture));
        ApplyPreviewAspect();
        PushOutputHint();
    }

    // Which inputs this build has (marvin_input_available; the analog ones only once the core has an
    // analog source). Asked again on every RefreshInputs, so they come back by themselves.
    [ObservableProperty] private bool _sVideoAvailable = true;
    [ObservableProperty] private bool _compositeAvailable = true;
    // null while available (no empty tooltip)
    [ObservableProperty] private string? _sVideoUnavailableText;
    [ObservableProperty] private string? _compositeUnavailableText;

    /// <summary>The core's reason the analog inputs are off ("" while both are available), shown under the inputs.</summary>
    [ObservableProperty] private string _analogUnavailableHint = "";

    /// <summary>Re-reads which inputs the core can bring up; an unavailable selected input falls back to DV.</summary>
    public void RefreshInputs()
    {
        SVideoAvailable = Native.InputAvailable(MarvinInput.SVideo, out var whyS);
        CompositeAvailable = Native.InputAvailable(MarvinInput.Composite, out var whyC);
        SVideoUnavailableText = SVideoAvailable || whyS.Length == 0 ? null : whyS;
        CompositeUnavailableText = CompositeAvailable || whyC.Length == 0 ? null : whyC;
        AnalogUnavailableHint = !SVideoAvailable ? whyS : !CompositeAvailable ? whyC : "";
        if (UsableInput(InputIndex) != InputIndex)
        {
            InputIndex = (int)MarvinInput.Dv;
        }
    }

    /// <summary>i if the core has that input, otherwise DV (a saved or command-line analog input).</summary>
    private static int UsableInput(int i) =>
        i != (int)MarvinInput.Dv && !Native.InputAvailable((MarvinInput)i, out _) ? (int)MarvinInput.Dv : i;

    // ================================================================== analog

    public ObservableCollection<StdItem> Standards { get; } = new();

    [ObservableProperty] private StdItem? _selectedStandard;

    partial void OnSelectedStandardChanged(StdItem? value)
    {
        if (value is not null)
        {
            SaveSetting("gui.std", ((int)value.Std).ToString(CultureInfo.InvariantCulture));
        }
        UpdateDecoderNotes();
        if (value is not null && Session is { IsInvalid: false } && !_loading)
        {
            Report(Native.SetStandard(Session, value.Std), "Could not set the video standard");
            // Hue is only meaningful for NTSC; the core flips marvin_control_info_t.enabled.
            RefreshControls();
        }
    }

    public ObservableCollection<ControlSliderViewModel> PictureSliders { get; } = new();

    public ControlSliderViewModel AudioGain { get; }

    /// <summary>The Additional options shown in the flyout under the video standard: the chosen
    /// decoder's options (the decoder choice itself is <see cref="DecoderChoice"/>) (the core's list, <see cref="Native.DecoderOptionList"/>).</summary>
    public ObservableCollection<ControlSliderViewModel> DecoderOptions { get; } = new();

    /// <summary>Every decoder option (MarvinControl.FirstDecoderOption .. Count - 1), shown or not.</summary>
    private readonly Dictionary<MarvinControl, ControlSliderViewModel> _decoderOptionsAll = new();

    /// <summary>Every control: the sliders, the audio gain and the decoder options.</summary>
    private IEnumerable<ControlSliderViewModel> AllControls => PictureSliders.Append(AudioGain).Concat(_decoderOptionsAll.Values);

    private bool _decoderListSoftware = true; // forces the first build

    /// <summary>Hardware or software decoder: at the top of the flyout, with its note.</summary>
    public ControlSliderViewModel DecoderChoice => _decoderOptionsAll[MarvinControl.Decoder];

    /// <summary>The hardware / software decoder choice is offered only where the core offers the raw
    /// capture image (araw, marvin_capture_image_available): not on phones; the software decoder is araw.</summary>
    public bool DecoderChoiceOffered { get; } = Native.CaptureImageAvailable(1);

    /// <summary>The decoder drop-down's entries.</summary>
    public ObservableCollection<DecoderItem> DecoderItems { get; } = new();

    /// <summary>The standards the software decoder does not do, and the software decoder while such a
    /// standard is chosen, are greyed out and say so.</summary>
    private void UpdateDecoderNotes()
    {
        bool sw = _decoderOptionsAll.TryGetValue(MarvinControl.Decoder, out var d) && d.Value != 0;
        foreach (var s in Standards)
        {
            s.IsEnabled = Native.StdItem(s.Std, sw, out string text);
            s.Name = text;
        }
        foreach (var i in DecoderItems)
        {
            i.IsEnabled = Native.DecoderItem(i.Value, SelectedStandard?.Std ?? MarvinStd.Auto, out string text);
            i.Name = text;
        }
    }

    /// <summary>The list's entry for a standard; one it does not offer (a command line's --std) is added.</summary>
    private StdItem StandardFor(MarvinStd std)
    {
        var item = Standards.FirstOrDefault(s => s.Std == std);
        if (item is null)
        {
            item = new StdItem(std) { Name = Native.StdName(std) };
            Standards.Add(item);
        }
        return item;
    }

    /// <summary>Shows the options of the decoder chosen now (hardware or software).</summary>
    private void RebuildDecoderOptions()
    {
        UpdateDecoderNotes();
        bool sw = _decoderOptionsAll.TryGetValue(MarvinControl.Decoder, out var d) && d.Value != 0;
        if (sw == _decoderListSoftware && DecoderOptions.Count > 0)
        {
            return;
        }
        _decoderListSoftware = sw;
        DecoderOptions.Clear();
        foreach (var c in Native.DecoderOptionList(sw))
        {
            if (c != MarvinControl.Decoder && _decoderOptionsAll.TryGetValue(c, out var o))
            {
                o.SetDecoder(sw);
                o.GroupHeader = Native.ControlGroup(c, sw);
                DecoderOptions.Add(o);
            }
        }
    }

    /// <summary>Sets every option shown back to its default (the video standard and the decoder
    /// choice stay).</summary>
    [RelayCommand]
    private void ResetDecoderOptions()
    {
        foreach (var o in DecoderOptions.ToList())
        {
            if (o.Control != MarvinControl.Decoder)
            {
                o.Value = o.Def;
            }
        }
    }

    /// <summary>Empty until the encoder probe is done (<see cref="RefreshFormats"/>).</summary>
    public ObservableCollection<FormatItem> AnalogFormats { get; } = new();

    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(AnalogAspectEnabled), nameof(AnalogEffectiveAspect), nameof(AnalogAspectHelp),
                              nameof(AnalogNameHelp))]
    private FormatItem? _analogFormat;

    /// <summary>A saved or command-line analog format the list may not have yet (see <see cref="RefreshFormats"/>).</summary>
    private MarvinFormat? _wantedAnalogFormat;

    /// <summary>The format settings the user chose (deinterlace, quality), stored per device.</summary>
    public FormatChoices FormatChoices { get; } = new();

    /// <summary>The analog format's settings, behind the gear next to its drop-down.</summary>
    public FormatOptionsViewModel AnalogFormatOptions { get; }

    /// <summary>File base name; also passed as the title (the core stores it where the format has one).</summary>
    [ObservableProperty] private string _analogName = "";
    [ObservableProperty] private string _analogOutputDir = "";

    public string AnalogOutputPath => CombinePath(AnalogOutputDir, AnalogName);

    partial void OnAnalogNameChanged(string value) => OnAnalogOutputChanged("gui.name_analog", value);
    partial void OnAnalogOutputDirChanged(string value) => OnAnalogOutputChanged("gui.dir_analog", value);

    private void OnAnalogOutputChanged(string key, string value)
    {
        SaveSetting(key, value);
        OnPropertyChanged(nameof(AnalogOutputPath));
        PushOutputHint();
    }

    private static string CombinePath(string dir, string name) =>
        string.IsNullOrWhiteSpace(name) ? "" : string.IsNullOrWhiteSpace(dir) ? name : System.IO.Path.Combine(dir, name);

    private static void SplitPath(string path, out string dir, out string name)
    {
        dir = System.IO.Path.GetDirectoryName(path) ?? "";
        name = System.IO.Path.GetFileName(path);
    }

    /// <summary>Stop after this long without signal; 0 = never. Analog's own setting
    /// (a lost RCA/S-Video signal isn't detected the same way as a DV/HDV dropout).</summary>
    [ObservableProperty] private double _analogIdleStopMinutes = 5;

    partial void OnAnalogIdleStopMinutesChanged(double value) =>
        SaveSetting("gui.idle_analog", ((int)value).ToString(CultureInfo.InvariantCulture));

    /// <summary>Stop after this long of capture time, signal or not; 0 = never.</summary>
    [ObservableProperty] private double _analogMaxDurationMinutes;

    partial void OnAnalogMaxDurationMinutesChanged(double value) =>
        SaveSetting("gui.duration_analog", ((int)value).ToString(CultureInfo.InvariantCulture));

    partial void OnAnalogFormatChanged(FormatItem? value)
    {
        AnalogFormatOptions.Format = value?.Format;
        SyncAnalogAspect();
        if (value is not null)
        {
            SaveSetting("gui.format_analog", ((int)value.Format).ToString(CultureInfo.InvariantCulture));
        }
        ApplyPreviewAspect();
        PushOutputHint();
    }

    /// <summary>Aspect override for analog sources (MarvinAspect order: Auto, 4:3, 16:9): the user's choice,
    /// kept while the drop-down is disabled.</summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(AnalogEffectiveAspect))]
    private int _analogAspectIndex;

    /// <summary>The analog aspect drop-down is enabled only for a format that stores an aspect (every
    /// analog format does today).</summary>
    public bool AnalogAspectEnabled => AnalogFormat?.SupportsAspect ?? false;

    /// <summary>The analog aspect the file and the preview use: the choice, or Auto while the drop-down is disabled.</summary>
    public MarvinAspect AnalogEffectiveAspect => AnalogAspectEnabled ? (MarvinAspect)AnalogAspectIndex : MarvinAspect.Auto;

    /// <summary>Tooltip of the analog aspect drop-down, from the core.</summary>
    public string AnalogAspectHelp => AnalogFormat is null ? "" : Native.FormatAspectHelp(AnalogFormat.Format);

    /// <summary>Tooltip of the analog name field, from the core: whether the selected format stores the title.</summary>
    public string AnalogNameHelp => Native.FormatTitleHelp(MarvinInput.SVideo, AnalogFormat?.Format ?? MarvinFormat.Count, MarvinFormat.Count);

    /// <summary>Shows the analog aspect in the format settings (the gear's flyout).</summary>
    private void SyncAnalogAspect() => AnalogFormatOptions?.SyncAspect(AnalogAspectIndex, AnalogAspectEnabled, AnalogAspectHelp);

    partial void OnAnalogAspectIndexChanged(int value)
    {
        SyncAnalogAspect();
        SaveSetting("gui.aspect_analog", value.ToString(CultureInfo.InvariantCulture));
        ApplyPreviewAspect();
    }

    // ================================================================== DV / HDV

    /// <summary>File base name for DV and HDV; also passed as the title (the core stores it in each file
    /// whose format has one).</summary>
    [ObservableProperty] private string _dvName = "";
    [ObservableProperty] private string _dvOutputDir = "";

    public string DvOutputPath => CombinePath(DvOutputDir, DvName);

    partial void OnDvNameChanged(string value) => OnDvOutputChanged("gui.name_dv", value);
    partial void OnDvOutputDirChanged(string value) => OnDvOutputChanged("gui.dir_dv", value);

    private void OnDvOutputChanged(string key, string value)
    {
        SaveSetting(key, value);
        OnPropertyChanged(nameof(DvOutputPath));
        PushOutputHint();
    }

    public ObservableCollection<KindSettingsViewModel> KindTabs { get; } = new();
    public KindSettingsViewModel DvSettings { get; }
    public KindSettingsViewModel HdvSettings { get; }

    /// <summary>Tooltip of the DV / HDV name field, from the core: which of the DV and HDV formats store the title.</summary>
    public string DvNameHelp => Native.FormatTitleHelp(MarvinInput.Dv, DvSettings.SelectedFormat?.Format ?? MarvinFormat.Count,
                                                       HdvSettings.SelectedFormat?.Format ?? MarvinFormat.Count);

    /// <summary>DV / HDV file-options tab. Follows the detected stream; remembered for the next start.</summary>
    [ObservableProperty] private int _selectedKindTabIndex;

    partial void OnSelectedKindTabIndexChanged(int value) =>
        SaveSetting("gui.last_kind", value.ToString(CultureInfo.InvariantCulture));

    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(DeckRewEnabled), nameof(DeckPlayEnabled), nameof(DeckStopEnabled), nameof(DeckFfEnabled), nameof(DeckSpeedEnabled),
                              nameof(PlayAndCaptureEnabled), nameof(ManualCaptureTip))]
    private MarvinDeckState _deckState = MarvinDeckState.Unknown;
    [ObservableProperty] private bool _isRewChecked;
    [ObservableProperty] private bool _isPlayChecked;
    [ObservableProperty] private bool _isStopChecked;
    [ObservableProperty] private bool _isFfChecked;
    [ObservableProperty] private bool _deckBusy;

    /// <summary>
    /// Re-entrancy guard: true while a status-driven deck update is being
    /// applied. The view's ToggleButton handlers check it (via
    /// <see cref="UserRequestedDeck"/>) so a checked-state change coming
    /// *from* the device never gets echoed back *to* the device as a command.
    /// </summary>
    private bool _applyingDeckStatus;

    private MarvinKind _lastStreamKind = MarvinKind.Dv;
    /// <summary>DV or HDV is arriving now (the last status).</summary>
    private bool _streaming;

    /// <summary>The tab whose options a capture takes: that of the stream arriving, else the one shown.</summary>
    private KindSettingsViewModel CaptureKind =>
        (_streaming ? _lastStreamKind == MarvinKind.Hdv : SelectedKindTabIndex == 1) ? HdvSettings : DvSettings;

    // ================================================================== preview strip

    [ObservableProperty] private bool _isMuted = true;
    [ObservableProperty] private bool _previewHasVideo;
    /// <summary>Drawing the preview fails (D3DPreview.Failed); set by the window before each Tick.</summary>
    public bool PreviewFailed { get; set; }

    /// <summary>
    /// The message box floating over the preview (black while there is no picture): its text and whether it
    /// shows. With a session both come from the core (marvin_preview_message, in ApplyStatus); without one it
    /// shows the view model's own text (no device, opening, ...).
    /// </summary>
    [ObservableProperty] private string _noVideoText = "No device open";
    [ObservableProperty] private bool _previewBoxVisible = true;
    /// <summary>Below that text once a capture has ended, until video comes in again: its counts (marvin_preview_capture_info).</summary>
    [ObservableProperty] private string _captureInfoText = "";
    [ObservableProperty] private bool _captureInfoVisible;
    /// <summary>"Saved tape-0001.avi" above those counts, with the "Show in folder" button.</summary>
    [ObservableProperty] private string _savedFileText = "";
    [ObservableProperty] private bool _savedFileVisible;
    /// <summary>The last file the last capture saved, whole path, until the next capture; "" for none.</summary>
    [ObservableProperty] private string _savedFilePath = "";

    /// <summary>
    /// No-signal timeout running during a capture: shown under "No camera or deck signal" as text and a
    /// bar that shrinks to 0 (the stop buttons' second line has its own text). The seconds come from the core.
    /// </summary>
    [ObservableProperty] private bool _noSignalCountdownVisible;
    [ObservableProperty] private string _noSignalCountdownText = "";
    [ObservableProperty] private double _noSignalCountdownFraction;   // 1 = full timeout left, 0 = stopping
    private string _analogStopLine = "";
    private double _activeIdleStopS;   // the timeout of the running capture, for the bar
    private double _activeDurationS;   // its per-pass time limit, for the taskbar

    /// <summary>Taskbar progress as decided by the core from the last status (see Native.StatusProgress).</summary>
    public MarvinProgressMode TaskbarMode { get; private set; }
    public double TaskbarFraction { get; private set; }

    /// <summary>Progress bar in the preview pane while the device is being prepared.</summary>
    [ObservableProperty] private bool _progressVisible;
    [ObservableProperty] private bool _progressIndeterminate = true;
    [ObservableProperty] private double _progressValue;

    private readonly IAudioMonitorService _audio = new WasapiAudioMonitorService();

    public string MuteGlyph => IsMuted ? "\uE74F" : "\uE767";     // Mute / Volume
    public string MuteActionName => IsMuted ? "Unmute" : "Mute";  // what a click does

    partial void OnIsMutedChanged(bool value)
    {
        OnPropertyChanged(nameof(MuteGlyph));
        OnPropertyChanged(nameof(MuteActionName));
        SaveGlobalSetting("gui.muted", value ? "1" : "0");
        _audio.IsMuted = value;
        if (Session is { IsInvalid: false })
        {
            // The core only keeps the PCM monitor ring filled while monitoring
            // is wanted; no audio stream is held open while muted.
            Native.MonitorEnable(Session, !value);
            if (value) _audio.Stop(); else _audio.Start();
        }
    }

    /// <summary>The aspect override that applies to what is arriving right now: the analog one, or
    /// the DV / HDV tab's, depending on the input and the detected stream; Auto where that format
    /// stores no aspect (its drop-down is disabled). Drives the preview.</summary>
    public MarvinAspect ActiveAspect => !IsDvInput
        ? AnalogEffectiveAspect
        : (_lastStreamKind == MarvinKind.Hdv ? HdvSettings : DvSettings).EffectiveAspect;

    private MarvinAspect? _appliedAspect;

    private void ApplyPreviewAspect()
    {
        if (Session is not { IsInvalid: false })
        {
            _appliedAspect = null;
            return;
        }
        var a = ActiveAspect;
        if (_appliedAspect != a)
        {
            Native.SetAspect(Session, a);
            _appliedAspect = a;
        }
    }

    /// <summary>
    /// Tell the core where the next capture would go, so the status snapshot
    /// can report free space and time left before capturing starts.
    /// </summary>
    public void PushOutputHint()
    {
        if (_loading || Session is not { IsInvalid: false } || IsCapturing)
        {
            return;
        }
        // as "Automatic rewind & capture": the core shows what it knows about the deck when that retries
        var o = BuildCaptureOpts(startDeck: true);
        Native.SetOutputHint(Session, in o);
    }

    // ================================================================== status bar

    [ObservableProperty] private string _statusLine = "Idle";

    /// <summary>Status bar, row 1 of the file item: the file being written while capturing, else the
    /// state ("Ready", "Preparing: ...") or the error. The full marvin_format_status_line text is only the
    /// automation name (live region).</summary>
    [ObservableProperty] private string _statusShortText = "No device open";

    /// <summary>Status bar, row 2 of the file item: "Capturing" (and the retry, while it works on a section) while a capture runs, else "".</summary>
    [ObservableProperty] private string _statusSubText = "";

    [ObservableProperty] private string _timecode = "--:--:--:--";
    /// <summary>Status bar time: the tape timecode for DV/HDV, the time since capture start for analog.</summary>
    [ObservableProperty] private string _statusTimeText = "--:--:--:--";
    [ObservableProperty] private string _statusTimeTip = "Tape timecode";
    /// <summary>Recording date and time from the tape (DV / HDV), "" when there is none.</summary>
    [ObservableProperty] private string _recDateText = "";
    [ObservableProperty] private string _deckStateText = "Deck: —";
    /// <summary>Tooltip / automation name of the deck status, from the core ("Deck: Playing — waiting for the deck to respond" while busy).</summary>
    [ObservableProperty] private string _deckTip = "Deck: —";
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(PlayAndCaptureEnabled), nameof(ManualCaptureTip))]
    private bool _signalLocked;
    [ObservableProperty] private string _signalLockText = "No signal";
    [ObservableProperty] private string _signalTypeText = "";
    [ObservableProperty] private string _signalTip = "No device open";
    // Frame counters, all from the core: total = since capture start (since app start while idle), clip = current file.
    [ObservableProperty] private string _framesTotalText = "0 · 0 err · 0 missed";
    [ObservableProperty] private string _statusTip = "";
    [ObservableProperty] private string _storageTip = "";
    [ObservableProperty] private string _storageFreeText = "";
    [ObservableProperty] private string _framesTip = "";
    /// <summary>A click on the frame counter resets it now (no video coming in; the core's rule).</summary>
    [ObservableProperty] private bool _framesResettable;
    [ObservableProperty] private string _sizeText = "0 B";
    [ObservableProperty] private double _audioPeakLeft = MeterFloorDb;
    [ObservableProperty] private double _audioPeakRight = MeterFloorDb;
    [ObservableProperty] private string _audioPeakText = "L — R —";
    [ObservableProperty] private double _audioHoldLeft = MeterFloorDb;
    [ObservableProperty] private double _audioHoldRight = MeterFloorDb;
    private readonly PeakHold _holdLeft = new(MeterFloorDb), _holdRight = new(MeterFloorDb);
    [ObservableProperty] private string _windowTitle = "MarvinCapture";
    [ObservableProperty] private int _tapePercent = -1;
    [ObservableProperty] private string _lastLogLine = "";

    public const double MeterFloorDb = -60;

    [ObservableProperty] private bool _diskLow;
    [ObservableProperty] private bool _hasDiskInfo;

    // Transient InfoBar
    [ObservableProperty] private bool _infoOpen;
    [ObservableProperty] private string _infoTitle = "";
    [ObservableProperty] private string _infoMessage = "";
    [ObservableProperty] private int _infoSeverity; // InfoBarSeverity: 0 info, 1 success, 2 warning, 3 error

    // "New version available" notice (own InfoBar so an error banner does not replace it)
    [ObservableProperty] private bool _updateOpen;
    [ObservableProperty] private string _updateTitle = "";
    [ObservableProperty] private string _updateMessage = "";
    [ObservableProperty] private string _updateUrl = "";
    public bool UpdateHasUrl => UpdateUrl.Length > 0;
    partial void OnUpdateUrlChanged(string value) => OnPropertyChanged(nameof(UpdateHasUrl));

    /// <summary>Asks the core whether a newer release is known (it downloads the version file at most
    /// once a week and remembers the answer; blocking, so it runs on a worker thread) and shows the
    /// notice on the UI thread. Fail-soft: anything but a clean "newer version available" shows nothing.</summary>
    public void CheckForUpdate(Microsoft.UI.Dispatching.DispatcherQueue ui)
    {
        _ = System.Threading.Tasks.Task.Run(() =>
        {
            try
            {
                if (!Native.UpdateRefresh(out var info, 5000))
                {
                    return;
                }
                string title = Native.FormatUpdate(in info);
                string notes = info.Notes.Trim();
                string url = info.DownloadUrl;
                if (title.Length == 0)
                {
                    return;
                }
                ui.TryEnqueue(() =>
                {
                    UpdateTitle = title;
                    UpdateMessage = notes;
                    UpdateUrl = url;
                    UpdateOpen = true;
                });
            }
            catch (Exception)
            {
                // no network / old core: no notice
            }
        });
    }

    /// <summary>Raised for every drained engine event, after the VM has applied it.</summary>
    public event EventHandler<EngineEventArgs>? EngineEvent;

    private bool _loading;

    public MainViewModel()
    {
        // The format lists stay empty until the encoder probe is done (ProbeEncoders, RefreshFormats):
        // listing them would run the probe on the UI thread.
        AnalogFormatOptions = new FormatOptionsViewModel(FormatChoices, analog: true)
        {
            AspectChosen = v => AnalogAspectIndex = v,   // the display aspect ratio, in the format's settings
        };
        DvSettings = new KindSettingsViewModel(MarvinKind.Dv, "DV", FormatChoices);
        HdvSettings = new KindSettingsViewModel(MarvinKind.Hdv, "HDV", FormatChoices);
        KindTabs.Add(DvSettings);
        KindTabs.Add(HdvSettings);
        FormatChoices.PropertyChanged += (_, e) => OnFormatChoiceChanged(e.PropertyName);

        foreach (var c in new[] { MarvinControl.Brightness, MarvinControl.Contrast, MarvinControl.Saturation,
                                  MarvinControl.Hue, MarvinControl.Sharpness })
        {
            PictureSliders.Add(new ControlSliderViewModel(c, OnSliderChanged));
        }
        AudioGain = new ControlSliderViewModel(MarvinControl.AudioGain, OnSliderChanged) { IsDb = true };
        for (var c = MarvinControl.FirstDecoderOption; c < MarvinControl.Count; c++)
        {
            _decoderOptionsAll[c] = new ControlSliderViewModel(c, OnSliderChanged);
        }
        RebuildDecoderOptions();
        RefreshInputs();

        foreach (var std in Native.StdList())
        {
            Standards.Add(new StdItem(std));
        }
        _selectedStandard = Standards[0];
        for (int v = DecoderChoice.Min; v <= DecoderChoice.Max; v++)
        {
            DecoderItems.Add(new DecoderItem(v));
        }
        UpdateDecoderNotes();

        foreach (var tab in KindTabs)
        {
            tab.RetryOptions.PropertyChanged += (_, _) => SaveKindSettings(tab);
            tab.PropertyChanged += (s, e) =>
            {
                SaveKindSettings((KindSettingsViewModel)s!);
                if (e.PropertyName is nameof(KindSettingsViewModel.SelectedFormat) or nameof(KindSettingsViewModel.AspectIndex))
                {
                    ApplyPreviewAspect(); // a format without an aspect makes it Auto
                    PushOutputHint();
                }
                if (e.PropertyName is nameof(KindSettingsViewModel.RepairOn) or nameof(KindSettingsViewModel.RepairMode))
                {
                    PushOutputHint();
                }
                if (e.PropertyName == nameof(KindSettingsViewModel.SelectedFormat))
                {
                    OnPropertyChanged(nameof(DvNameHelp));
                }
            };
        }
    }

    private void OnSliderChanged(MarvinControl c, int value)
    {
        if (Session is { IsInvalid: false })
        {
            Native.SetControl(Session, c, value);
            // an AGC switch enables its fixed gain, and so on: the core says which
            if (c >= MarvinControl.FirstDecoderOption)
            {
                RefreshControls();
            }
        }
        if (c == MarvinControl.Decoder)
        {
            RebuildDecoderOptions();
        }
        SaveSetting($"gui.control_{(int)c}", value.ToString(CultureInfo.InvariantCulture));
        foreach (var (other, v) in Native.ControlLinked(c, value))
        {
            if (AllControls.FirstOrDefault(s => s.Control == other) is { } slider)
            {
                slider.Value = v; // comes back here: applied and saved
            }
        }
    }

    private void OnFormatChoiceChanged(string? property)
    {
        var c = FormatChoices;
        var (key, value) = property switch
        {
            nameof(FormatChoices.DeinterlaceAnalog) => ("gui.deinterlace_analog", c.DeinterlaceAnalog),
            nameof(FormatChoices.DeinterlaceDv) => ("gui.deinterlace_dv", c.DeinterlaceDv),
            nameof(FormatChoices.QualityAnalog) => ("gui.quality_analog", c.QualityAnalog),
            nameof(FormatChoices.QualityDv) => ("gui.quality_dv", c.QualityDv),
            nameof(FormatChoices.PcmAudio) => ("gui.pcm_audio", c.PcmAudio),
            nameof(FormatChoices.PcmAudioMkv) => ("gui.pcm_audio_mkv", c.PcmAudioMkv),
            nameof(FormatChoices.TimecodeTrack) => ("gui.timecode_track", c.TimecodeTrack),
            _ => ("", 0),
        };
        if (key.Length > 0)
        {
            SaveSetting(key, value.ToString(CultureInfo.InvariantCulture));
        }
        PushOutputHint();
    }

    /// <summary>
    /// Finds out once which H.264 / HEVC encoders this machine has (marvin_encoders_probe opens each,
    /// 50-300 ms; blocking, so on a worker thread), then fills the format lists, which offer those
    /// formats only where the encoder opened. Call it early at startup.
    /// </summary>
    public void ProbeEncoders(Microsoft.UI.Dispatching.DispatcherQueue ui)
    {
        _ = System.Threading.Tasks.Task.Run(() =>
        {
            try
            {
                Native.EncodersProbe();
            }
            catch (Exception)
            {
                // no core / old core: the lists are filled all the same
            }
            ui.TryEnqueue(() => RefreshFormats());
        });
    }

    /// <summary>
    /// (Re)fills the analog, DV and HDV format lists (marvin_formats; returns at once after the probe).
    /// A saved or command-line choice that arrived while the lists were empty is selected now; a
    /// format this machine does not offer falls back to the kind's default on screen, without
    /// overwriting the stored choice.
    /// </summary>
    public void RefreshFormats()
    {
        bool wasLoading = _loading;
        _loading = true;
        try
        {
            var keep = AnalogFormat?.Format ?? _wantedAnalogFormat;
            AnalogFormats.Clear(); // the ComboBox may push a null selection meanwhile
            foreach (var f in Native.Formats(MarvinKind.Analog))
            {
                AnalogFormats.Add(new FormatItem(f));
            }
            AnalogFormat = AnalogFormats.FirstOrDefault(f => f.Format == keep)
                           ?? AnalogFormats.FirstOrDefault(f => f.IsDefault)
                           ?? AnalogFormats.FirstOrDefault();
            foreach (var k in KindTabs)
            {
                k.RefreshFormats();
            }
        }
        finally
        {
            _loading = wasLoading;
        }
        PushOutputHint();
    }

    /// <summary>Selects an analog format (saved or from the command line), now or once the list has it.</summary>
    private void SelectAnalogFormat(MarvinFormat format)
    {
        _wantedAnalogFormat = format;
        var af = AnalogFormats.FirstOrDefault(f => f.Format == format);
        if (af is not null)
        {
            AnalogFormat = af;
        }
    }

    /// <summary>Re-applies the last-used proc-amp / gain values to a freshly opened device.</summary>
    private void ApplySavedControls()
    {
        if (Session is not { IsInvalid: false })
        {
            return;
        }
        foreach (var slider in AllControls)
        {
            var saved = LoadSetting($"gui.control_{(int)slider.Control}");
            if (int.TryParse(saved, NumberStyles.Integer, CultureInfo.InvariantCulture, out var v))
            {
                Native.SetControl(Session, slider.Control, v);
            }
        }
    }

    // ================================================================== enumeration / open

    /// <summary>The core's device watcher has not made its first list yet (the list is empty meanwhile).</summary>
    public bool DevicesPending { get; private set; }

    /// <summary>
    /// Re-reads the device list: the core's device watcher keeps it (marvin_devices_list), so this
    /// never waits for USB. While the first list is being made nothing changes here; the device
    /// watch then calls this again.
    /// </summary>
    public void RefreshDevices()
    {
        var infos = Native.DevicesList();
        DevicesPending = infos is null;
        if (infos is null)
        {
            if (Session is null)
            {
                NoVideoText = StatusShortText = Native.DevicesListText(-1);
            }
            return;
        }
        var keepId = SelectedDevice?.Id;

        // Rebuild in place (keeps the ComboBox's selection stable when nothing changed).
        var fresh = infos.Select(i => new DeviceItemViewModel(i, IsCapturing && i.Id == _openedDeviceId)).ToList();
        bool same = fresh.Count == Devices.Count &&
                    fresh.Zip(Devices).All(p => p.First.Id == p.Second.Id && p.First.State == p.Second.State &&
                                                p.First.IsCapturingHere == p.Second.IsCapturingHere &&
                                                p.First.ShortId == p.Second.ShortId);
        if (!same)
        {
            Devices.Clear();
            foreach (var d in fresh)
            {
                Devices.Add(d);
            }
        }
        NoDevices = Devices.Count == 0;
        if (Session is null)
        {
            NoVideoText = StatusShortText = Native.DevicesListText(Devices.Count);
        }

        if (keepId is not null)
        {
            var match = Devices.FirstOrDefault(d => d.Id == keepId);
            if (!ReferenceEquals(match, SelectedDevice))
            {
                SelectedDevice = match;
            }
        }
    }

    private string _lastPickNote = "";

    /// <summary>
    /// The device to open while none is open (startup, device list changes): the core's rule
    /// (marvin_device_pick_initial: --device, else the one used last time, else the first usable one).
    /// When that is not the device asked for / used last time the core says so, shown once.
    /// </summary>
    public DeviceItemViewModel? PickInitialDevice(string? preferredId)
    {
        var infos = Devices.Select(d => d.Info).ToArray();
        int i = Native.DevicePickInitial(infos, preferredId, LoadGlobalSetting("gui.last_device"), out var note);
        if (note.Length > 0 && note != _lastPickNote)
        {
            ShowInfo("", note, i >= 0 ? 0 : 2);
        }
        _lastPickNote = note;
        return i >= 0 && i < Devices.Count ? Devices[i] : null;
    }

    /// <summary>Opens <see cref="SelectedDevice"/>, closing whatever was open before.</summary>
    public bool OpenSelectedDevice()
    {
        CloseSession();
        var dev = SelectedDevice;
        if (dev is null)
        {
            NoVideoText = NoDevices ? "No devices found" : "No device selected";
            return false;
        }
        if (!dev.IsUsable)
        {
            ShowInfo(dev.Name, dev.OpenProblem ?? "This device can't be opened right now.", 2);
            NoVideoText = dev.StatusText;
            return false;
        }

        var status = Native.Open(dev.Id, out var session);
        if (status != MarvinStatus.Ok || session is null)
        {
            ShowInfo("Could not open the device", $"{dev.Name}: {Native.ErrorText(status)}", 3);
            NoVideoText = "Could not open the device";
            return false;
        }

        Session = session;
        _openedDeviceId = dev.Id;
        var remember = Native.DeviceRememberValue(dev.Info); // "" for a replay file: keep the last unit
        if (remember.Length > 0)
        {
            SaveGlobalSetting("gui.last_device", remember);
            Native.DeviceRecentAdd(dev.Info);
            UpdateJumpList();
        }
        _lastPickNote = "";

        _appliedAspect = null;
        ApplyPreviewAspect();
        Native.MonitorEnable(Session, !IsMuted);
        var s = Session;
        _audio.SetSource((buf, max) => Native.MonitorRead(s, buf, max), on => Native.MonitorEnable(s, on));
        _audio.IsMuted = IsMuted;
        if (!IsMuted)
        {
            _audio.Start();
        }
        // the standard and the controls first: the input's bring-up opens with them (the decoder
        // choice picks the image, acap or araw), not with the defaults and then again
        if (SelectedStandard is not null)
        {
            Native.SetStandard(Session, SelectedStandard.Std);
        }
        ApplySavedControls();
        Report(Native.SetInput(Session, SelectedInput), "Could not prepare the device");
        RefreshControls();
        NoVideoText = "Preparing device…";
        PushOutputHint();
        return true;
    }

    /// <summary>The taskbar jump list's "Recent devices" (also after a relabel: the texts hold the labels).</summary>
    public static void UpdateJumpList() =>
        Controls.RecentDevicesJumpList.Update(Native.DeviceRecentHeading(), Native.DeviceRecents());

    public void RefreshControls()
    {
        if (Session is not { IsInvalid: false })
        {
            return;
        }
        foreach (var slider in AllControls)
        {
            if (Native.GetControl(Session, slider.Control, out var info) == MarvinStatus.Ok)
            {
                slider.LoadFrom(in info);
            }
        }
        RebuildDecoderOptions();
    }

    /// <summary>With the software decoder's automatic gain the video gain slider is disabled and shows the gain
    /// the decoder has set now (the core returns it as the value, marvin_get_control): re-read it on every tick,
    /// only while it is disabled. LoadFrom does not write the value back (the user's fixed gain stays).</summary>
    private void RefreshLiveGain()
    {
        if (Session is not { IsInvalid: false } ||
            !_decoderOptionsAll.TryGetValue(MarvinControl.VideoGain, out var gain) || gain.IsEnabled)
        {
            return;
        }
        if (Native.GetControl(Session, MarvinControl.VideoGain, out var info) == MarvinStatus.Ok &&
            info.Enabled == 0 && info.Value != gain.Value)
        {
            gain.LoadFrom(in info);
        }
    }

    private void RefreshLiveTexts()
    {
        foreach (var control in new[] { MarvinControl.VideoGain, MarvinControl.SwAutoGain })
        {
            if (Session is { IsInvalid: false } && _decoderOptionsAll.TryGetValue(control, out var option))
            {
                option.LiveText = Native.ControlLiveText(Session, control);
            }
        }
    }

    public void CloseSession()
    {
        if (Session is null)
        {
            return;
        }
        _openedDeviceId = null;
        _audio.Stop();
        _audio.SetSource(null, null); // never call into a closed session
        Session.Dispose(); // marvin_close_async: the core closes it on a thread of its own
        Session = null;
        SessionState = MarvinState.Closed;
        SessionStateText = "No device open";
        StatusShortText = "No device open";
        IsCapturing = false;
        PreviewHasVideo = false;
        PreviewBoxVisible = true;
        CaptureInfoText = "";
        CaptureInfoVisible = false;
        SavedFilePath = SavedFileText = "";
        SavedFileVisible = false;
    }

    // ================================================================== deck

    /// <summary>Called by the view when the user clicks a deck button (Eject included).</summary>
    public void UserRequestedDeck(MarvinDeckCmd cmd)
    {
        if (_applyingDeckStatus || Session is not { IsInvalid: false })
        {
            return;
        }
        if (IsCapturing)
        {
            return; // the deck buttons are disabled during capture
        }
        Report(Native.Deck(Session, cmd), "Deck command failed");
    }

    /// <summary>Called by the view when the user picks item i of the playback speed menu.</summary>
    public void UserRequestedCounterReset()
    {
        if (FramesResettable && Session is { IsInvalid: false })
        {
            Report(Native.ResetCounters(Session), "Could not reset the counters");
        }
    }

    /// <summary>A click on the status bar's deck item: forget what was learned about how this deck winds.</summary>
    public void UserRequestedDeckLearnedReset()
    {
        if (_deckLearnedResettable && Session is { IsInvalid: false })
        {
            Report(Native.ResetDeckLearned(Session), "Could not reset the deck's parameters");
        }
    }

    public void UserRequestedDeckSpeed(int i)
    {
        if (Session is not { IsInvalid: false } || IsCapturing)
        {
            return;
        }
        Report(Native.DeckSpeed(Session, i), "Deck command failed");
    }

    // the status snapshot's camera_name ("Vendor Model", "" without one), shown before the deck state
    private string _cameraName = "";

    // the deck tooltip's lines about how the deck winds ("" for none), and whether a click resets them
    private string _deckLearned = "";
    private bool _deckLearnedResettable;

    private void ApplyDeckStatus(MarvinDeckState state, bool busy)
    {
        DeckBusy = busy;
        _applyingDeckStatus = true;
        try
        {
            DeckState = state;
            IsRewChecked = state == MarvinDeckState.Rewinding;
            IsPlayChecked = state is MarvinDeckState.Playing or MarvinDeckState.Recording;
            IsStopChecked = state == MarvinDeckState.Stopped;
            IsFfChecked = state == MarvinDeckState.FastForward;
            DeckStateText = Native.FormatDeckState(state, _cameraName);
            DeckTip = Native.FormatDeckTip(state, busy) + (_deckLearned.Length > 0 ? "\n\n" + _deckLearned : "");
        }
        finally
        {
            _applyingDeckStatus = false;
        }
    }

    public bool IsApplyingDeckStatus => _applyingDeckStatus;

    // ================================================================== capture

    /// <summary>Capture options from the current UI state; <paramref name="startDeck"/> = "Play and capture".</summary>
    public MarvinCaptureOpts BuildCaptureOpts(bool startDeck, bool rewindFirst = false)
    {
        var o = Native.CaptureOptsDefaults();
        bool analog = !IsDvInput;
        o.Path = analog ? AnalogOutputPath : DvOutputPath;
        o.FirstNumber = Native.NextFileNumber(o.Path); // every file is "name-NNNN.ext": continue after the highest one

        if (AnalogFormat is not null) o.FormatAnalog = AnalogFormat.Format;
        if (DvSettings.SelectedFormat is not null) o.FormatDv = DvSettings.SelectedFormat.Format;
        if (HdvSettings.SelectedFormat is not null) o.FormatHdv = HdvSettings.SelectedFormat.Format;

        // The DV input auto-detects DV vs HDV, and a tape can switch between them. Each file gets its
        // own kind's aspect (Aspect: analog or the DV tab, AspectHdv: the HDV tab; Auto where the format
        // stores none) and the name as its title (the core leaves it out of formats that have none).
        // Scene split, the two stops and the error repair come from the tab matching what is arriving now
        // (nothing yet: the one shown).
        var kind = CaptureKind;
        o.Title = analog ? AnalogName : DvName;
        o.Aspect = analog ? AnalogEffectiveAspect : DvSettings.EffectiveAspect;
        o.AspectHdv = HdvSettings.EffectiveAspect;
        o.SceneSplit = !analog && kind.SplitChecked && (kind.SelectedFormat?.SupportsSceneSplit ?? false) ? 1 : 0;
        o.IdleStopMinutes = (int)Math.Max(0, analog ? AnalogIdleStopMinutes : kind.IdleStopMinutes);
        o.MaxDurationMinutes = (int)Math.Max(0, analog ? AnalogMaxDurationMinutes : kind.MaxDurationMinutes);
        if (!analog)
        {
            kind.ApplyRepair(ref o, startDeck);
        }
        o.StartDeck = startDeck ? 1 : 0;
        o.RewindFirst = rewindFirst ? 1 : 0; // "Play and capture": start of tape, then play

        // The format settings of the input being captured (DV and HDV share the DV ones); the core
        // ignores those that do not apply to the format, -1 = leave the core's default.
        int deinterlace = FormatChoices.DeinterlaceFor(analog);
        int quality = FormatChoices.QualityFor(analog);
        if (deinterlace >= 0) o.Deinterlace = deinterlace;
        if (quality >= 0) o.VideoQuality = quality;
        o.PcmAudio = FormatChoices.PcmAudioFor(o.FormatHdv);   // -1 = the format's default
        if (FormatChoices.TimecodeTrack >= 0) o.TimecodeTrack = FormatChoices.TimecodeTrack;
        return o;
    }

    public MarvinStatus CheckOutput(in MarvinCaptureOpts o, out MarvinOutputCheck check)
    {
        check = MarvinOutputCheck.Create();
        return Session is { IsInvalid: false } ? Native.CheckOutput(Session, in o, out check) : MarvinStatus.ErrState;
    }

    public MarvinStatus StartCapture(in MarvinCaptureOpts o, bool overwrite)
    {
        if (Session is not { IsInvalid: false })
        {
            return MarvinStatus.ErrState;
        }
        var st = Native.CaptureStart(Session, in o, overwrite);
        if (st == MarvinStatus.Ok)
        {
            if (InfoSeverity == 3)
            {
                InfoOpen = false; // a stale error must not colour the taskbar of a running capture
            }
            OnPropertyChanged(nameof(PlayAndCaptureEnabled));
            OnPropertyChanged(nameof(DvAutoCaptureEnabled));
            OnPropertyChanged(nameof(DvAutoCaptureTip));
            OnPropertyChanged(nameof(DvAutoStopRed));
            OnPropertyChanged(nameof(DvAutoIdle));
        }
        Report(st, "Could not start the capture");
        return st;
    }

    public void StopCapture()
    {
        if (Session is { IsInvalid: false })
        {
            Report(Native.CaptureStop(Session), "Could not stop the capture");
        }
    }

    /// <summary>Taskbar "Start capture": the main start action of the current mode (analog Capture, DV/HDV Manual capture), same enable rule as that button.</summary>
    public bool TaskbarStartEnabled => !IsCapturing && (IsDvInput ? PlayAndCaptureEnabled : CaptureEnabled);

    /// <summary>Taskbar "Stop capture": whenever the in-window stop buttons can stop.</summary>
    public bool TaskbarStopEnabled => IsCapturing && CanStop;

    /// <summary>Stops the way the capture was started (manual: tape keeps running; automatic: tape stops too).</summary>
    public void StopCaptureAsStarted()
    {
        if (Session is { IsInvalid: false })
        {
            Report(Native.CaptureStopAsStarted(Session), "Could not stop the capture");
        }
    }

    /// <summary>Stops the capture and decides about the tape: true = deck Stop, false = leave it running.</summary>
    public void StopCapture(bool stopDeck)
    {
        if (Session is { IsInvalid: false })
        {
            Report(Native.CaptureStop(Session, stopDeck), "Could not stop the capture");
        }
    }

    // ================================================================== polling

    // The core reports the loudest peak since the previous status read and
    // resets it, so every read (the 100 ms tick and the meter tick) must pass
    // through FeedMeter; the meter tick then publishes the max with a decay.
    private double _meterAccL = double.NegativeInfinity, _meterAccR = double.NegativeInfinity;
    private long _meterLastTick;
    private const double MeterDecayDbPerSecond = 30;

    // The tooltip text takes the peak over everything read since the previous status tick: the
    // meter timer's reads would otherwise take the peaks away from the single read of the tick.
    private double _textPeakL = double.NegativeInfinity, _textPeakR = double.NegativeInfinity;

    private void FeedMeter(in MarvinStatusSnapshot st)
    {
        _meterAccL = Math.Max(_meterAccL, st.AudioPeakDb0);
        _meterAccR = Math.Max(_meterAccR, st.AudioPeakDb1);
        _textPeakL = Math.Max(_textPeakL, st.AudioPeakDb0);
        _textPeakR = Math.Max(_textPeakR, st.AudioPeakDb1);
    }

    /// <summary>Meter timer (~30 Hz): fresh status read, peak with a short decay.</summary>
    public void UpdateMeters()
    {
        if (Session is { IsInvalid: false } && Native.GetStatus(Session, out var st) == MarvinStatus.Ok)
        {
            FeedMeter(in st);
        }
        long now = Environment.TickCount64;
        double dt = _meterLastTick == 0 ? 0 : Math.Min(0.25, (now - _meterLastTick) / 1000.0);
        _meterLastTick = now;
        double fall = MeterDecayDbPerSecond * dt;
        double l = Math.Clamp(_meterAccL, MeterFloorDb, 0);
        double r = Math.Clamp(_meterAccR, MeterFloorDb, 0);
        _meterAccL = _meterAccR = double.NegativeInfinity;
        AudioPeakLeft = Math.Max(l, AudioPeakLeft - fall);
        AudioPeakRight = Math.Max(r, AudioPeakRight - fall);
        // Hold tick follows the true (undecayed) peaks.
        AudioHoldLeft = _holdLeft.Push(l);
        AudioHoldRight = _holdRight.Push(r);
    }

    public void Tick()
    {
        // The core's own log lines (process-wide, session or not). Only the
        // console sees these: some warnings are routine retries, not worth a
        // banner. The session's events below go to both.
        while (Native.PollProcessEvent(out var pe))
        {
            ConsoleOutput.WriteEvent(in pe);
        }

        if (Session is not { IsInvalid: false })
        {
            return;
        }

        if (Native.GetStatus(Session, out var st) == MarvinStatus.Ok)
        {
            ApplyStatus(in st);
        }

        RefreshLiveGain();
        RefreshLiveTexts();

        // A handler can end the session (the window closes, a device is dropped): stop draining
        // then, the next tick has a session again or none.
        var polled = Session;
        while (ReferenceEquals(Session, polled) && polled is { IsInvalid: false } && Native.PollEvent(polled, out var evt))
        {
            HandleEvent(in evt);
        }
    }

    /// <summary>The open device's list entry (the selection, if the list doesn't have it).</summary>
    private DeviceItemViewModel? OpenDevice =>
        Devices.FirstOrDefault(d => d.Id == _openedDeviceId) ?? SelectedDevice;

    /// <summary>The open device is plugged in through a USB hub (core hub_depth &gt; 0; advisory).</summary>
    private bool OpenDeviceBehindHub => OpenDevice is { IsBehindHub: true };

    private void ApplyStatus(in MarvinStatusSnapshot st)
    {
        SessionState = st.State;
        SessionStateText = Native.FormatState(in st);

        StatusLine = Native.FormatStatusLine(in st);
        StatusShortText = Native.FormatStatusShort(in st, OpenDeviceBehindHub, out bool hubReady);
        bool capturingState = Native.StateIsCapturing(st.State);
        if (capturingState)
        {
            // the running capture's own limits and deck mode, from the core: a capture a script
            // started has them too
            _captureWithDeck = st.CaptureWithDeck != 0;
            _activeIdleStopS = st.CaptureIdleStopS;
            _activeDurationS = st.CaptureDurationS;
        }
        StatusSubText = capturingState ? SessionStateText : "";
        SavedFilePath = st.State == MarvinState.Ready ? st.SavedFile : "";
        string tip = StatusSubText.Length > 0 && StatusSubText != StatusShortText
            ? $"{StatusSubText}\n{StatusShortText}" : StatusShortText;
        // one assignment: a tooltip string that changes and changes back every tick would never show
        StatusTip = SavedFilePath.Length > 0 ? tip + "\nClick to show the file in its folder" : tip;
        if (hubReady && OpenDevice?.HubHint is { } hint)
        {
            StatusTip = hint;
        }

        Timecode = string.IsNullOrEmpty(st.Timecode) ? "--:--:--:--" : st.Timecode;
        if (st.Input == MarvinInput.Dv)
        {
            StatusTimeText = Timecode;
            StatusTimeTip = "Tape timecode";
        }
        else
        {
            StatusTimeText = TimeSpan.FromSeconds(Math.Max(0, st.ElapsedS)).ToString(@"hh\:mm\:ss", CultureInfo.InvariantCulture);
            StatusTimeTip = "Time since capture start";
        }

        RecDateText = st.Input == MarvinInput.Dv ? st.RecDatetime : "";

        SignalLocked = st.Signal != 0;
        SignalLockText = SignalLocked ? "Receiving" : "No signal";
        SignalTypeText = Native.FormatSignal(in st);
        SignalTip = Native.FormatSignalTip(in st);

        FramesTotalText = Native.FormatFrames(in st);
        string resetHint = Native.CountersResetHint(st.State, SignalLocked);
        FramesResettable = resetHint.Length > 0;
        FramesTip = Native.FormatFramesDetail(in st) + (FramesResettable ? "\n" + resetHint : "");
        SizeText = Native.FormatSizes(in st);

        FeedMeter(in st);
        AudioPeakText = $"Audio peak left {FormatDb((float)_textPeakL)}, right {FormatDb((float)_textPeakR)}";
        _textPeakL = _textPeakR = double.NegativeInfinity;

        TapePercent = st.TapePercent;
        bool is60Hz = st.Is60Hz != 0; // the format settings' data rate line
        AnalogFormatOptions.Is60Hz = DvSettings.FormatOptions.Is60Hz = HdvSettings.FormatOptions.Is60Hz = is60Hz;
        // The DV / HDV tab follows the stream: when its kind changes, and when it begins to arrive (the
        // other tab may have been opened meanwhile).
        bool streaming = IsDvInput && st.Signal != 0 && st.StreamKind is MarvinKind.Dv or MarvinKind.Hdv;
        bool kindChanged = _lastStreamKind != st.StreamKind;
        if (st.StreamKind is MarvinKind.Dv or MarvinKind.Hdv && (kindChanged || (streaming && !_streaming)))
        {
            SelectedKindTabIndex = st.StreamKind == MarvinKind.Hdv ? 1 : 0;
        }
        _streaming = streaming;
        if (kindChanged)
        {
            _lastStreamKind = st.StreamKind;
            ApplyPreviewAspect();
            PushOutputHint();
        }

        DiskLow = st.DiskLow != 0;
        StorageFreeText = Native.FormatStorageFree(in st);
        StorageTip = Native.FormatStorageDetail(in st) + "\n\nClick to open the output folder";
        HasDiskInfo = st.DiskFreeBytes > 0;

        IsCapturing = capturingState;

        _cameraName = st.CameraName;
        _deckLearned = Native.FormatDeckLearned(in st, out _deckLearnedResettable);
        ApplyDeckStatus(st.Deck, st.DeckBusy != 0);

        // One place says why there is no picture: the core's own sentence (bring-up step,
        // "no camera found", "no signal on the composite input", ...) and whether to say it.
        bool box = Native.PreviewMessage(in st, PreviewHasVideo, PreviewFailed, PreviewBoxVisible, out var boxText);
        if (box)
        {
            NoVideoText = boxText;
        }
        PreviewBoxVisible = box;
        CaptureInfoText = Native.PreviewCaptureInfo(in st);
        CaptureInfoVisible = CaptureInfoText.Length > 0;
        SavedFileText = Native.FormatSavedFile(in st);
        SavedFileVisible = CaptureInfoVisible && SavedFileText.Length > 0;
        string countdown = Native.FormatStopCountdown(in st);
        bool counting = countdown.Length > 0;
        if (counting)
        {
            NoSignalCountdownText = countdown;
            NoSignalCountdownFraction = _activeIdleStopS > 0 ? Math.Clamp(st.IdleStopRemainingS / _activeIdleStopS, 0, 1) : 0;
        }
        UpdateStopSubtitles(in st);
        NoSignalCountdownVisible = counting;
        ProgressVisible = st.State == MarvinState.Preparing;
        ProgressIndeterminate = st.ProgressPercent < 0;
        ProgressValue = Math.Max(0, st.ProgressPercent);
        TaskbarMode = Native.StatusProgress(in st, _activeIdleStopS, _activeDurationS, out var taskbarFraction);
        TaskbarFraction = taskbarFraction;

        // Deck buttons have nothing to talk to without a camera (analog inputs report -1).
        DeckAvailable = !IsDvInput || st.CameraPresent != 0;
        DeckCanEject = IsDvInput ? st.DeckCanEject : 0;
        _deckSpeedMissing = IsDvInput ? st.DeckSpeedMissing : 0;
        DvSettings.DeckSlowPlay = IsDvInput ? st.DeckSlowPlay : -1;
        DvSettings.DeckSpeedMissing = _deckSpeedMissing;
        var labels = new string[Native.DeckSpeedCount()];
        for (int i = 0; i < labels.Length; i++) labels[i] = Native.FormatDeckSpeedLabel(in st, i);
        _deckSpeedLabels = labels;
        var slow = new string[Native.SlowSpeedCount()];
        for (int i = 0; i < slow.Length; i++) slow[i] = Native.FormatSlowSpeedLabel(in st, i);
        DvSettings.SlowSpeedLabels = string.Join('\n', slow); // (raises only when it changed)

        WindowTitle = Native.FormatWindowTitle(in st, SelectedDevice?.DisplayName);
    }

    /// <summary>
    /// Second line of the stop buttons (marvin_format_stop_line): only on the button the running capture was started with.
    /// </summary>
    private void UpdateStopSubtitles(in MarvinStatusSnapshot st)
    {
        string line = Native.FormatStopLine(in st);
        string analog = IsDvInput ? "" : line;
        string manual = IsDvInput && !_captureWithDeck ? line : "";
        string auto = IsDvInput && _captureWithDeck ? line : "";
        ManualSubtitle = manual;
        AutoSubtitle = auto;
        if (_analogStopLine != analog)
        {
            _analogStopLine = analog;
            OnPropertyChanged(nameof(AnalogSubtitle));
        }
    }

    [ObservableProperty] private string _manualSubtitle = "";
    [ObservableProperty] private string _autoSubtitle = "";

    private static string FormatDb(float db) => db <= -143 ? "silent" : $"{db:0.0} dBFS";

    private void HandleEvent(in MarvinEvent evt)
    {
        ConsoleOutput.WriteEvent(in evt);
        switch (evt.Kind)
        {
            case MarvinEventKind.Log:
                LastLogLine = evt.Text;
                if (evt.A >= 3)
                {
                    ShowInfo("Error", evt.Text, 3);
                }
                else if (evt.A == 2)
                {
                    ShowInfo("Warning", evt.Text, 2);
                }
                break;
            case MarvinEventKind.Error:
                ShowInfo("Error", evt.Text, 3);
                break;
            case MarvinEventKind.FileOpened:
                LastLogLine = $"Writing {evt.Text}";
                break;
            case MarvinEventKind.FileClosed:
                LastLogLine = (MarvinStatus)evt.A == MarvinStatus.Ok
                    ? $"Saved {evt.Text}"
                    : $"{evt.Text} may be incomplete. {Native.ErrorText((MarvinStatus)evt.A)}";
                if ((MarvinStatus)evt.A != MarvinStatus.Ok)
                {
                    ShowInfo("A file could not be completed", LastLogLine, 3);
                }
                break;
            case MarvinEventKind.Scene:
                LastLogLine = $"Scene {evt.A}";
                break;
            case MarvinEventKind.Retry:
                LastLogLine = evt.Text;
                break;
            case MarvinEventKind.Deck:
                ApplyDeckStatus((MarvinDeckState)evt.A, DeckBusy);
                break;
            case MarvinEventKind.InputFormat:
                RefreshControls(); // e.g. hue enabled/disabled after a 50/60 Hz change
                break;
            case MarvinEventKind.Devices:
                RefreshDevices();
                break;
            case MarvinEventKind.CaptureEnded:
                LastLogLine = evt.Text; // abnormal: MainWindow's dialog; the status bar shows it either way
                break;
            case MarvinEventKind.State:
                SessionState = (MarvinState)evt.A;
                RefreshDevices(); // badge: Open / Capturing
                RefreshControls(); // e.g. the decoder choice: greyed out only while capturing
                break;
            case MarvinEventKind.Step:
            case MarvinEventKind.Message:
                LastLogLine = evt.Text;
                break;
            case MarvinEventKind.Done:
                // A = exit code (docs/cli.md), Text = the reason when it is not 0
                if (evt.A == 0)
                {
                    ShowInfo("Done", "The command-line steps finished.", 1);
                }
                else
                {
                    ShowInfo("Command line stopped", evt.Text.Length > 0 ? evt.Text : $"Exit code {evt.A}", 3);
                }
                break;
        }
        EngineEvent?.Invoke(this, new EngineEventArgs(evt.Kind, evt.A, evt.Text));
    }

    // ================================================================== info bar

    public void ShowInfo(string title, string message, int severity)
    {
        InfoTitle = title;
        InfoMessage = message;
        InfoSeverity = severity;
        InfoOpen = true;
    }

    private void Report(MarvinStatus st, string what)
    {
        if (st != MarvinStatus.Ok)
        {
            ShowInfo(what, Native.ErrorText(st), st == MarvinStatus.ErrState ? 2 : 3);
        }
    }

    // ================================================================== settings

    // Every option except the app-global ones (window geometry, last device, mute) is stored per
    // device: the core builds the "dev_<GUID>." key prefix (marvin_device_settings_key). With no device
    // selected there is no scope: loads give the defaults and nothing is written.
    private string? _settingsScope;

    /// <summary>The selected device's settings prefix, or null when no device is selected.</summary>
    private static string? ScopeFor(DeviceItemViewModel d)
    {
        try
        {
            return Native.DeviceSettingsPrefix(d.Serial, d.Id);
        }
        catch (Exception)
        {
            return null;
        }
    }

    /// <summary>Per-device settings are reloaded whenever another device is selected (not while capturing).</summary>
    partial void OnSelectedDeviceChanged(DeviceItemViewModel? value)
    {
        if (value is null || IsCapturing)
        {
            return;
        }
        var scope = ScopeFor(value);
        if (scope != _settingsScope)
        {
            _settingsScope = scope;
            LoadSettings();
        }
    }

    private string LoadSetting(string key, string fallback = "") =>
        _settingsScope is null ? fallback : LoadGlobalSetting(_settingsScope + key, fallback);

    private static string LoadGlobalSetting(string key, string fallback = "")
    {
        try
        {
            return Native.SettingsGet(key, fallback);
        }
        catch (Exception)
        {
            return fallback;
        }
    }

    private void SaveSetting(string key, string value)
    {
        if (_settingsScope is not null)
        {
            SaveGlobalSetting(_settingsScope + key, value);
        }
    }

    private void SaveGlobalSetting(string key, string value)
    {
        if (_loading)
        {
            return;
        }
        try
        {
            Native.SettingsSet(key, value);
        }
        catch (Exception)
        {
            // settings are best effort
        }
    }

    private void SaveKindSettings(KindSettingsViewModel k)
    {
        var p = k.SettingsPrefix;
        if (k.SelectedFormat is not null)
        {
            SaveSetting($"gui.format_{p}", ((int)k.SelectedFormat.Format).ToString(CultureInfo.InvariantCulture));
        }
        SaveSetting($"gui.split_{p}", k.SplitIntoScenes ? "1" : "0");
        static string Whole(double v) => double.IsNaN(v) ? "0" : ((int)Math.Round(v)).ToString(CultureInfo.InvariantCulture);
        SaveSetting($"gui.retry_{p}", k.RepairOn ? "1" : "0");
        SaveSetting($"gui.repair_mode_{p}", ((int)k.RepairMode).ToString(CultureInfo.InvariantCulture));
        SaveSetting($"gui.slow_speed_{p}", k.SlowSpeed.ToString(CultureInfo.InvariantCulture));
        SaveSetting($"gui.retry_attempts_{p}", Whole(k.RetryOptions.Attempts));
        SaveSetting($"gui.retry_ignore_{p}", Whole(k.RetryOptions.IgnoreStartSeconds));
        SaveSetting($"gui.idle_{p}", ((int)k.IdleStopMinutes).ToString(CultureInfo.InvariantCulture));
        SaveSetting($"gui.duration_{p}", ((int)k.MaxDurationMinutes).ToString(CultureInfo.InvariantCulture));
        SaveSetting($"gui.aspect_{p}", k.AspectIndex.ToString(CultureInfo.InvariantCulture));
    }

    private int LoadInt(string key, int fallback) =>
        int.TryParse(LoadSetting(key), NumberStyles.Integer, CultureInfo.InvariantCulture, out var v) ? v : fallback;

    /// <summary>App-global (not per-device) settings, read once at startup.</summary>
    public void LoadGlobalSettings()
    {
        _loading = true;
        try
        {
            // Muted unless the user unmuted last time: a live monitor into
            // speakers next to the source's microphone is a feedback loop.
            IsMuted = LoadGlobalSetting("gui.muted", "1") != "0";
        }
        finally
        {
            _loading = false;
        }
    }

    /// <summary>Loads the selected device's settings (defaults for a device never seen before).</summary>
    private void LoadSettings()
    {
        _loading = true;
        try
        {
            InputIndex = UsableInput(Math.Clamp(LoadInt("gui.last_input", 0), 0, 2));
            AnalogAspectIndex = Math.Clamp(LoadInt("gui.aspect_analog", 0), 0, 2);
            LoadOutput("analog", "analog", out var analogDir, out var analogName);
            AnalogOutputDir = analogDir;
            AnalogName = analogName;
            AnalogIdleStopMinutes = Math.Max(0, LoadInt("gui.idle_analog", 5));
            AnalogMaxDurationMinutes = Math.Max(0, LoadInt("gui.duration_analog", 0));
            SelectedKindTabIndex = Math.Clamp(LoadInt("gui.last_kind", 0), 0, 1);
            _lastStreamKind = SelectedKindTabIndex == 1 ? MarvinKind.Hdv : MarvinKind.Dv;
            int std = LoadInt("gui.std", (int)MarvinStd.Auto);
            SelectedStandard = Standards.FirstOrDefault(x => (int)x.Std == std) ?? Standards[0];
            LoadOutput("dv", "tape", out var dvDir, out var dvName);
            DvOutputDir = dvDir;
            DvName = dvName;

            int fa = LoadInt("gui.format_analog", -1);
            if (fa >= 0)
            {
                SelectAnalogFormat((MarvinFormat)fa);
            }

            // -1 (or missing) = the format's own default (marvin_format_options)
            FormatChoices.DeinterlaceAnalog = LoadInt("gui.deinterlace_analog", -1);
            FormatChoices.DeinterlaceDv = LoadInt("gui.deinterlace_dv", -1);
            FormatChoices.QualityAnalog = LoadInt("gui.quality_analog", -1);
            FormatChoices.QualityDv = LoadInt("gui.quality_dv", -1);
            FormatChoices.PcmAudio = LoadInt("gui.pcm_audio", -1);
            FormatChoices.PcmAudioMkv = LoadInt("gui.pcm_audio_mkv", -1);
            FormatChoices.TimecodeTrack = LoadInt("gui.timecode_track", -1);

            foreach (var k in KindTabs)
            {
                var p = k.SettingsPrefix;
                int f = LoadInt($"gui.format_{p}", -1);
                if (f >= 0)
                {
                    k.ApplyFormat((MarvinFormat)f);
                }
                k.SplitIntoScenes = LoadInt($"gui.split_{p}", 1) != 0;
                k.RepairOn = LoadInt($"gui.retry_{p}", 0) != 0;
                k.RepairMode = (MarvinRepairMode)Math.Clamp(LoadInt($"gui.repair_mode_{p}", 0), 0, (int)MarvinRepairMode.Count - 1);
                k.SlowSpeed = LoadInt($"gui.slow_speed_{p}", 0);
                // 0 / missing = the core's default (marvin_retry_setting_range)
                var r = k.RetryOptions;
                int ra = LoadInt($"gui.retry_attempts_{p}", 0);
                r.Attempts = ra > 0 ? ra : Native.RetrySettingRange(Native.RetrySetting.Attempts).Default;
                r.IgnoreStartSeconds = Math.Clamp(LoadInt($"gui.retry_ignore_{p}", Native.RetrySettingRange(Native.RetrySetting.IgnoreStartSeconds).Default),
                                                  r.IgnoreMin, r.IgnoreMax);
                k.IdleStopMinutes = Math.Max(0, LoadInt($"gui.idle_{p}", 5));
                k.MaxDurationMinutes = Math.Max(0, LoadInt($"gui.duration_{p}", 0));
                k.AspectIndex = Math.Clamp(LoadInt($"gui.aspect_{p}", 0), 0, 2);
            }
        }
        finally
        {
            _loading = false;
        }
    }

    /// <summary>Loads the directory and name for this device, falling back to the defaults.</summary>
    private void LoadOutput(string key, string defaultName, out string dir, out string name)
    {
        dir = LoadSetting($"gui.dir_{key}");
        name = LoadSetting($"gui.name_{key}");
        if (dir.Length == 0)
        {
            dir = Environment.GetFolderPath(Environment.SpecialFolder.MyVideos);
        }
        if (name.Length == 0)
        {
            name = defaultName;
        }
    }

    // ================================================================== command line

    /// <summary>
    /// Applies the settings a command line gave before its first action (marvin_script_settings) over
    /// the loaded settings: input, standard, formats, aspect, split, the format settings
    /// (deinterlace, quality) and the analog controls (which are applied when the
    /// device opens, like the saved ones). The title and --keep-raw have no
    /// field in this window; the script's own captures use them.
    /// </summary>
    public void ApplyScriptSettings(in MarvinScriptSettings l)
    {
        if (l.HasInput != 0)
        {
            InputIndex = UsableInput((int)l.Input); // an input this build lacks: DV
        }
        if (l.HasStd != 0)
        {
            var std = l.Std;
            SelectedStandard = StandardFor(std);
        }
        bool analog = !IsDvInput;
        if (l.HasFormatAnalog != 0)
        {
            SelectAnalogFormat(l.FormatAnalog);
        }
        if (l.HasFormatDv != 0)
        {
            DvSettings.ApplyFormat(l.FormatDv);
        }
        if (l.HasFormatHdv != 0)
        {
            HdvSettings.ApplyFormat(l.FormatHdv);
        }
        if (l.HasSplit != 0)
        {
            DvSettings.SplitIntoScenes = HdvSettings.SplitIntoScenes = l.Split != 0;
        }
        if (l.HasAspect != 0)
        {
            // --aspect applies to the kinds the chosen input can deliver.
            if (analog) AnalogAspectIndex = (int)l.Aspect;
            else DvSettings.AspectIndex = HdvSettings.AspectIndex = (int)l.Aspect;
        }
        // --deinterlace and --quality likewise (DV and HDV share theirs); --ffv1-compression is one setting.
        if (l.HasDeinterlace != 0)
        {
            FormatChoices.SetDeinterlace(analog, l.Deinterlace);
        }
        if (l.HasVideoQuality != 0)
        {
            FormatChoices.SetQuality(analog, l.VideoQuality);
        }
        if (l.HasPcmAudio != 0)
        {
            FormatChoices.PcmAudio = FormatChoices.PcmAudioMkv = l.PcmAudio;
        }
        if (l.HasTimecodeTrack != 0)
        {
            FormatChoices.TimecodeTrack = l.TimecodeTrack;
        }
        foreach (var slider in AllControls)
        {
            if (l.Control(slider.Control) is int v)
            {
                SaveSetting($"gui.control_{(int)slider.Control}", v.ToString(CultureInfo.InvariantCulture));
            }
        }
    }

    public MarvinStatus RunScript(MarvinScriptHandle script)
    {
        if (Session is not { IsInvalid: false })
        {
            return MarvinStatus.ErrState;
        }
        var st = Native.ScriptRun(Session, script);
        Report(st, "Could not run the command line");
        return st;
    }

    public void Dispose()
    {
        CloseSession();
        _audio.Dispose();
    }
}

public sealed partial class EngineEventArgs : EventArgs
{
    public MarvinEventKind Kind { get; }
    public int A { get; }
    public string Text { get; }

    public EngineEventArgs(MarvinEventKind kind, int a, string text)
    {
        Kind = kind;
        A = a;
        Text = text;
    }
}

/// <summary>Highest value of the last 10 s, for the meters' peak-hold tick.</summary>
public sealed class PeakHold
{
    private static readonly long WindowMs = 10_000;
    private readonly double _floor;
    private readonly System.Collections.Generic.Queue<(long T, double V)> _samples = new();

    public PeakHold(double floor) => _floor = floor;

    public double Push(double value)
    {
        long now = Environment.TickCount64;
        _samples.Enqueue((now, value));
        while (_samples.Count > 0 && now - _samples.Peek().T > WindowMs)
        {
            _samples.Dequeue();
        }
        double max = _floor;
        foreach (var (_, v) in _samples)
        {
            max = Math.Max(max, v);
        }
        return max;
    }
}
