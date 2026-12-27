using System;
using System.IO;
using Microsoft.Win32;
using Windows.Data.Xml.Dom;
using Windows.UI.Notifications;

namespace PinnacleCapture.Services;

/// <summary>
/// Desktop notifications for a capture that ended in the background. The app is unpackaged and has no
/// Start menu shortcut to carry an AppUserModelID, so the name and icon Windows shows are registered under
/// HKCU\Software\Classes\AppUserModelId. Best effort: if Windows refuses, there is no notification.
/// </summary>
internal sealed class CaptureNotifier
{
    private const string AppId = "MarvinCapture.GUI";

    private readonly Action _clicked;
    private readonly Action<string> _showFile;
    private ToastNotifier? _notifier;
    private ToastNotification? _last; // keeps its Activated handler alive

    /// <param name="clicked">The user clicked a notification; called on a thread pool thread.</param>
    /// <param name="showFile">Its "Show in folder" button, with the file; also on a thread pool thread.</param>
    public CaptureNotifier(Action clicked, Action<string> showFile)
    {
        _clicked = clicked;
        _showFile = showFile;
    }

    /// <summary>Shows a notification; the body may have several lines. savedFile: "" or the file for a
    /// "Show in folder" button.</summary>
    public void Show(string title, string body, string savedFile)
    {
        try
        {
            _notifier ??= Register();
            var xml = new XmlDocument();
            xml.LoadXml("<toast><visual><binding template=\"ToastGeneric\"><text/><text/></binding></visual>" +
                        (savedFile.Length > 0 ? "<actions><action content=\"Show in folder\" arguments=\"show\"/></actions>" : "") +
                        "</toast>");
            var texts = xml.GetElementsByTagName("text");
            texts.Item(0).AppendChild(xml.CreateTextNode(title));
            texts.Item(1).AppendChild(xml.CreateTextNode(body));
            var toast = new ToastNotification(xml);
            toast.Activated += (_, args) =>
            {
                if (args is ToastActivatedEventArgs { Arguments: "show" })
                {
                    _showFile(savedFile);
                }
                else
                {
                    _clicked();
                }
            };
            _notifier.Show(toast);
            _last = toast;
        }
        catch (Exception ex)
        {
            ConsoleOutput.Write("warning: no notification: " + ex.Message);
        }
    }

    private static ToastNotifier Register()
    {
        using (var key = Registry.CurrentUser.CreateSubKey(@"Software\Classes\AppUserModelId\" + AppId))
        {
            key.SetValue("DisplayName", "MarvinCapture");
            key.SetValue("IconUri", Path.Combine(AppContext.BaseDirectory, "Assets", "AppIcon.ico"));
        }
        return ToastNotificationManager.CreateToastNotifier(AppId);
    }
}
