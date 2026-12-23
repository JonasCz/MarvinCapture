using Microsoft.UI.Xaml.Controls;
using PinnacleCapture.ViewModels;

namespace PinnacleCapture.Views;

/// <summary>The Flyout content of the "DV/HDV error repair..." gear: retry, and half speed play.</summary>
public sealed partial class RetryOptionsView : UserControl
{
    public RetryOptionsView(KindSettingsViewModel kind)
    {
        Kind = kind;
        Options = kind.RetryOptions;
        InitializeComponent();
    }

    public KindSettingsViewModel Kind { get; }
    public RetryOptionsViewModel Options { get; }

    public bool Both(bool a, bool b) => a && b;
}
