using Microsoft.UI.Xaml.Controls;
using PinnacleCapture.Interop;
using PinnacleCapture.ViewModels;

namespace PinnacleCapture.Views;

/// <summary>The Flyout content of the error repair gear: the mode and its settings.</summary>
public sealed partial class RetryOptionsView : UserControl
{
    public RetryOptionsView(KindSettingsViewModel kind)
    {
        Kind = kind;
        Options = kind.RetryOptions;
        InitializeComponent();
        // before the bindings set SelectedIndex (on Loading)
        for (int i = 0; i < kind.RepairModeCount; i++)
        {
            ModeBox.Items.Add(new ComboBoxItem { Content = Native.RepairModeLabel((MarvinRepairMode)i) });
        }
        for (int i = 0; i < Native.RetryAttemptsCount(); i++)
        {
            AttemptsBox.Items.Add(new ComboBoxItem { Content = Native.RetryAttemptsLabel(i) });
        }
        for (int i = 0; i < Native.SlowSpeedCount(); i++)
        {
            SpeedBox.Items.Add(new ComboBoxItem { Content = Native.SlowSpeedLabel(i) });
        }
        UpdateItems();
        kind.PropertyChanged += (_, e) =>
        {
            if (e.PropertyName is nameof(KindSettingsViewModel.DeckSlowPlay) or nameof(KindSettingsViewModel.DeckSpeedMissing)
                or nameof(KindSettingsViewModel.SlowSpeedLabels))
            {
                UpdateItems();
            }
        };
    }

    public KindSettingsViewModel Kind { get; }
    public RetryOptionsViewModel Options { get; }

    public bool Both(bool a, bool b) => a && b;

    /// <summary>Greys out what the deck does not have; the speeds with what is known of them.</summary>
    private void UpdateItems()
    {
        for (int i = 0; i < ModeBox.Items.Count; i++)
        {
            ((ComboBoxItem)ModeBox.Items[i]).IsEnabled = Kind.RepairModeAllowed(i);
        }
        var labels = Kind.SlowSpeedLabels.Split('\n');
        for (int i = 0; i < SpeedBox.Items.Count; i++)
        {
            if (i < labels.Length)
            {
                ((ComboBoxItem)SpeedBox.Items[i]).Content = labels[i];
            }
            ((ComboBoxItem)SpeedBox.Items[i]).IsEnabled = Kind.SlowSpeedAllowed(i);
        }
    }
}
