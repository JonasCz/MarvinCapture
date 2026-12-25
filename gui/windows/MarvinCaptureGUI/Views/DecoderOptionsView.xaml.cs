using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Documents;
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
        // the core's note: text between two _ is italic
        string[] parts = vm.DecoderChoice.Note.Split('_');
        for (int i = 0; i < parts.Length; i++)
        {
            DecoderNote.Inlines.Add(new Run
            {
                Text = parts[i],
                FontStyle = i % 2 == 1 ? Windows.UI.Text.FontStyle.Italic : Windows.UI.Text.FontStyle.Normal,
            });
        }
    }

    public MainViewModel VM { get; }

    /// <summary>Greys out the entries that cannot be chosen (a container's IsEnabled cannot be bound from the
    /// item template). The ComboBox makes the containers only after this event: hence the queue.</summary>
    private void OnDropDownOpened(object? sender, object e)
    {
        var box = (ComboBox)sender!;
        DispatcherQueue.TryEnqueue(Microsoft.UI.Dispatching.DispatcherQueuePriority.Low, () => GreyOut(box));
    }

    private static void GreyOut(ComboBox box)
    {
        for (int i = 0; i < box.Items.Count; i++)
        {
            if (box.ContainerFromIndex(i) is ComboBoxItem c && box.Items[i] is NotedItem item)
            {
                c.IsEnabled = item.IsEnabled;
            }
        }
    }
}
