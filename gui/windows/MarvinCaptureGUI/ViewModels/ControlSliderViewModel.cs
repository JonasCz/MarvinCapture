using System.Collections.ObjectModel;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using PinnacleCapture.Interop;

namespace PinnacleCapture.ViewModels;

/// <summary>One analog control, sourced from marvin_get_control: a proc-amp slider (brightness ... audio gain)
/// or one of the decoder's further options, shown as a slider, a toggle or a choice (marvin_control_kind).</summary>
public sealed partial class ControlSliderViewModel : ObservableObject
{
    public MarvinControl Control { get; }
    public MarvinControlKind Kind { get; }
    public bool IsSlider => Kind == MarvinControlKind.Slider;
    public bool IsToggle => Kind == MarvinControlKind.Toggle;
    public bool IsChoice => Kind == MarvinControlKind.Choice;
    /// <summary>The core's help text, for the tooltip ("" for none).</summary>
    [ObservableProperty] [NotifyPropertyChangedFor(nameof(ToolTip))] private string _help = "";
    /// <summary><see cref="Help"/> plus what is measured right now (marvin_control_live_text).</summary>
    public string ToolTip => LiveText.Length == 0 ? Help : $"{Help}\n\n{LiveText}";
    [ObservableProperty] [NotifyPropertyChangedFor(nameof(ToolTip))] private string _liveText = "";
    /// <summary>A decoder option starts a new group in the Additional options flyout: its header, else ""
    /// (the core's, marvin_control_group; it depends on the decoder chosen).</summary>
    [ObservableProperty] [NotifyPropertyChangedFor(nameof(HasGroupHeader))] private string _groupHeader = "";
    public bool HasGroupHeader => GroupHeader.Length > 0;
    /// <summary>A note shown under the control (marvin_control_note), else "".</summary>
    public string Note { get; }
    public bool HasNote => Note.Length > 0;
    /// <summary>Why it is greyed out (marvin_control_disabled_text), shown while it is; "" for none.</summary>
    public string DisabledText { get; }
    public bool ShowDisabledText => !IsEnabled && DisabledText.Length > 0;
    partial void OnIsEnabledChanged(bool value) => OnPropertyChanged(nameof(ShowDisabledText));
    /// <summary>A choice's items, min..max (marvin_format_control_value).</summary>
    public ObservableCollection<string> Choices { get; } = new();
    private readonly System.Action<MarvinControl, int> _onChanged;

    [ObservableProperty] private string _label = "";
    [ObservableProperty] private int _min;
    [ObservableProperty] private int _max;
    [ObservableProperty] private int _step = 1;
    [ObservableProperty] private int _def;
    [ObservableProperty] private int _value;
    [ObservableProperty] private bool _isEnabled = true;
    [ObservableProperty] private bool _isDb;

    /// <summary>Display text: audio gain is dB*10 in the API, shown as one decimal of dB; the decoder options'
    /// texts are the core's.</summary>
    public string ValueText => Control >= MarvinControl.FirstDecoderOption ? Native.FormatControlValue(Control, Value)
                               : IsDb ? $"{Value / 10.0:0.0} dB" : Value.ToString();

    /// <summary>A toggle's state.</summary>
    public bool IsOn
    {
        get => Value != 0;
        set => Value = value ? 1 : 0;
    }

    /// <summary>A choice's position in <see cref="Choices"/>.</summary>
    public int ChoiceIndex
    {
        get => Value - Min;
        set
        {
            if (value >= 0)
            {
                Value = Min + value;
            }
        }
    }

    private bool _suppressChange;

    public ControlSliderViewModel(MarvinControl control, System.Action<MarvinControl, int> onChanged)
    {
        Control = control;
        _onChanged = onChanged;
        Kind = Native.ControlKind(control);
        Help = Native.ControlHelp(control, software: false);
        Note = Native.ControlNote(control);
        DisabledText = Native.ControlDisabledText(control);
        // label, range and default before a device reports its own (no device yet)
        if (Native.ControlDefaults(control, out MarvinControlInfo info) == MarvinStatus.Ok)
        {
            LoadFrom(info);
        }
    }

    /// <summary>The label and help for the decoder chosen (some controls are in both lists).</summary>
    public void SetDecoder(bool software)
    {
        Label = Native.ControlLabel(Control, software);
        Help = Native.ControlHelp(Control, software);
    }

    public void LoadFrom(in MarvinControlInfo info)
    {
        _suppressChange = true;
        Label = info.Label;
        Min = info.Min;
        Max = info.Max;
        if (IsChoice && Choices.Count != Max - Min + 1)
        {
            Choices.Clear();
            for (int v = Min; v <= Max; v++)
            {
                Choices.Add(Native.FormatControlValue(Control, v));
            }
        }
        Step = info.Step <= 0 ? 1 : info.Step;
        Def = info.Def;
        Value = info.Value;
        IsEnabled = info.Enabled != 0;
        _suppressChange = false;
        OnPropertyChanged(nameof(ValueText));
        OnPropertyChanged(nameof(IsOn));
        OnPropertyChanged(nameof(ChoiceIndex));
    }

    /// <summary>Slider.Value is a double; this adapts it to the integer API value.</summary>
    public double SliderValue
    {
        get => Value;
        set => Value = (int)System.Math.Round(value);
    }

    public string ResetName => $"Reset {Label} to default";

    partial void OnLabelChanged(string value) => OnPropertyChanged(nameof(ResetName));

    partial void OnValueChanged(int value)
    {
        OnPropertyChanged(nameof(ValueText));
        OnPropertyChanged(nameof(SliderValue));
        OnPropertyChanged(nameof(IsOn));
        OnPropertyChanged(nameof(ChoiceIndex));
        if (!_suppressChange)
        {
            _onChanged(Control, value);
        }
    }

    [RelayCommand]
    private void ResetToDefault() => Value = Def;
}
