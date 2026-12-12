using Microsoft.UI.Xaml.Controls;
using PinnacleCapture.ViewModels;

namespace PinnacleCapture.Views;

/// <summary>The Flyout content of the analog panel's Additional options gear: the video standard and the
/// decoder's further options.</summary>
public sealed partial class DecoderOptionsView : UserControl
{
    public DecoderOptionsView(MainViewModel vm)
    {
        VM = vm;
        InitializeComponent();
    }

    public MainViewModel VM { get; }
}
