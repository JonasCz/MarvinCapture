using System;
using System.ComponentModel;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.UI;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Windowing;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Controls.Primitives;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using PinnacleCapture.Controls;
using PinnacleCapture.Interop;
using PinnacleCapture.Preview;
using PinnacleCapture.Services;
using PinnacleCapture.ViewModels;
using PinnacleCapture.Views;
using Windows.Graphics;
using Windows.Storage.Pickers;

namespace PinnacleCapture;

public sealed partial class MainWindow : Window
{
    // Logical (DIP) minimum size; converted to physical pixels for the presenter.
    private const int MinWidthDip = 1000;
    private const int MinHeightDip = 640;

    public MainViewModel VM { get; } = new();

    private readonly nint _hwnd;
    private readonly DispatcherQueueTimer _statusTimer;
    private readonly DispatcherQueueTimer _meterTimer;
    private Thread? _deviceWatch;
    private volatile bool _closing;
    private readonly TaskbarButton _taskbar;
    private readonly SessionEndGuard _sessionEnd;
    private readonly IconicThumbnail _iconicThumb;
    private (int W, int H) _iconicSize = (145, 109); // the supplied thumbnail's bitmap; until the first request the usual one at 100 %
    private bool _released;
    private readonly SemaphoreSlim _dialogGate = new(1, 1);

    private D3DPreview? _preview;
    private string? _openedDeviceId;
    private bool _startupDone;
    private bool _selectWhenListed;   // startup is waiting for the core's first device list

    private bool _allowClose;
    private bool _finalizingForClose;

    private bool _keepingAwake;

    // command line
    private MarvinScriptHandle? _script;
    private string _scriptDevice = "";
    private MarvinScriptSettings _scriptSettings;
    private bool _pendingScript;
    private bool _scriptRunning;
    private string? _launchError;
    private bool _showHelpOnStart;

    private readonly CaptureNotifier _notifier;
    private readonly KindSettingsView _dvView;
    private readonly KindSettingsView _hdvView;

    public MainWindow()
    {
        InitializeComponent();
        BuildSpeedMenu();
        // Which H.264 / HEVC encoders exist: probed once on a worker thread (it opens each encoder),
        // then the format lists are filled. Until then they are empty, so the UI thread never waits.
        VM.ProbeEncoders(DispatcherQueue);

        _hwnd = WinRT.Interop.WindowNative.GetWindowHandle(this);
        _taskbar = new TaskbarButton(_hwnd);
        _notifier = new CaptureNotifier(() => DispatcherQueue.TryEnqueue(ShowFromNotification),
            path => DispatcherQueue.TryEnqueue(() => ShowInFolder(path)));
        _sessionEnd = new SessionEndGuard(_hwnd, () => VM.IsCapturing, VM.StopCapture, SaveWindowGeometry, ReleaseSession);
        _iconicThumb = new IconicThumbnail(_hwnd, DispatcherQueue,
            RenderIconicThumbnail,
            live => _preview?.SetThumbnailLive(live),
            () => _preview?.LastThumbnailInfo ?? "no preview");
        ConsoleOutput.RegisterCtrlHandler(DispatcherQueue, ReleaseSession);
        // Raised inside the window procedure: handle on the next dispatcher turn.
        _taskbar.StartClicked += () => DispatcherQueue.TryEnqueue(() => _ = TaskbarStartAsync());
        _taskbar.StopClicked += () => DispatcherQueue.TryEnqueue(TaskbarStop);

        Title = "MarvinCapture";
        ExtendsContentIntoTitleBar = true;
        SetTitleBar(AppTitleBar);
        if (Microsoft.UI.Composition.SystemBackdrops.MicaController.IsSupported())
        {
            SystemBackdrop = new MicaBackdrop(); // follows the system light/dark theme by itself
            RootGrid.Background = null;          // let Mica show through
        }
        // else (Windows 10): keep the solid SolidBackgroundFillColorBaseBrush theme background.


        // The two "Settings for" pages share one cell with the same collapse rules as the input panels.
        _dvView = new KindSettingsView(VM.DvSettings);
        _hdvView = new KindSettingsView(VM.HdvSettings);
        KindSwitch.Children.Add(_dvView);
        KindSwitch.Children.Add(_hdvView);
        AnalogFormatFlyout.Content = new FormatOptionsView(VM.AnalogFormatOptions);
        DecoderOptionsFlyout.Content = new DecoderOptionsView(VM);

        ConfigureAppWindow();

        _statusTimer = DispatcherQueue.CreateTimer();
        _statusTimer.Interval = TimeSpan.FromMilliseconds(100);
        _statusTimer.Tick += (_, _) => OnStatusTick();
        // Audio meters run faster than the status tick (~30 Hz) with their own decay.
        _meterTimer = DispatcherQueue.CreateTimer();
        _meterTimer.Interval = TimeSpan.FromMilliseconds(33);
        _meterTimer.Tick += (_, _) => VM.UpdateMeters();

        VM.PropertyChanged += VM_PropertyChanged;
        VM.EngineEvent += VM_EngineEvent;

        ParseCommandLine();
        Closed += MainWindow_Closed;
        VM.RefreshPerfWarnings();
        VM.CheckForUpdate(DispatcherQueue); // background; shows a banner only if a newer version exists
        Activated += (_, _) => VM.RefreshPerfWarnings(); // the plan may have been changed meanwhile
    }

    private void PowerPlanBar_Closed(InfoBar sender, InfoBarClosedEventArgs args)
    {
        if (args.Reason == InfoBarCloseReason.CloseButton)
        {
            VM.DismissPowerPlanWarning();
        }
    }

    private void UpdateDownload_Click(object sender, RoutedEventArgs e)
    {
        try
        {
            if (Uri.TryCreate(VM.UpdateUrl, UriKind.Absolute, out var uri) && (uri.Scheme == "https" || uri.Scheme == "http"))
            {
                Process.Start(new ProcessStartInfo(uri.AbsoluteUri) { UseShellExecute = true });
            }
        }
        catch (Exception)
        {
            // no browser: nothing sensible to do
        }
    }

    private void OpenPowerOptions_Click(object sender, RoutedEventArgs e)
    {
        try
        {
            Process.Start(new ProcessStartInfo("control.exe", "/name Microsoft.PowerOptions") { UseShellExecute = true });
        }
        catch (Exception)
        {
            // nothing sensible to do; the message already names the setting
        }
    }

    // ================================================================== x:Bind helpers

    public static Visibility Collapsed(bool value) => value ? Visibility.Collapsed : Visibility.Visible;
    public static bool Both(bool a, bool b) => a && b;
    public static double OpaqueIf(bool value) => value ? 1.0 : 0.0;
    public static string DevicePlaceholder(bool none) => none ? "No devices found" : "Select a device";
    public static Thickness PlayGlyphNudge(bool capturing) => capturing ? new Thickness(0) : new Thickness(2, 0, 0, 0);
    public static Visibility HasText(string text) => text.Length > 0 ? Visibility.Visible : Visibility.Collapsed;
    public static bool HasDevice(DeviceItemViewModel? d) => d is not null;

    public static double EnabledOpacity(bool enabled) => enabled ? 1.0 : 0.45;
    public static string StartStopName(bool capturing) => capturing ? "Stop capture" : "Start capture";
    public static string Label(string name, string value) => $"{name}: {value}";
    public static string StorageName(string tip, bool low) => (low ? "Low disk space. " : "Storage: ") + tip;
    /// <summary>"DV · PAL" with a signal (the check mark says so), "No signal · DV" without.</summary>
    public static string SignalText(bool locked, string lockText, string type) =>
        type.Length == 0 ? lockText : locked ? type : lockText + " · " + type;
    public static Visibility Shown(bool value) => value ? Visibility.Visible : Visibility.Collapsed;

    public static InfoBarSeverity Severity(int s) => s switch
    {
        1 => InfoBarSeverity.Success,
        2 => InfoBarSeverity.Warning,
        3 => InfoBarSeverity.Error,
        _ => InfoBarSeverity.Informational,
    };

    // ================================================================== window setup

    private double Scale => Math.Max(1, Win32.GetDpiForWindow(_hwnd)) / 96.0;

    private void ConfigureAppWindow()
    {
        var aw = AppWindow;
        try
        {
            // title bar, taskbar and Alt+Tab (the exe's own icon is the csproj's ApplicationIcon)
            aw.SetIcon(Path.Combine(AppContext.BaseDirectory, "Assets", "AppIcon.ico"));
            TitleIcon.Source = new Microsoft.UI.Xaml.Media.Imaging.SvgImageSource(
                new Uri(Path.Combine(AppContext.BaseDirectory, "Assets", "logo.svg")));
        }
        catch (Exception)
        {
            // a missing asset leaves the default icon; never fatal
        }
        UpdateMinimumSize();
        RestoreWindowGeometry();

        aw.Closing += AppWindow_Closing;
        aw.Changed += AppWindow_Changed;
    }

    private void RestoreWindowGeometry()
    {
        var aw = AppWindow;
        var saved = SafeSettingsGet("gui.window");
        var parts = saved.Split(',');
        var area = default(DisplayArea);
        if (parts.Length == 4 &&
            parts.All(p => int.TryParse(p, NumberStyles.Integer, CultureInfo.InvariantCulture, out _)))
        {
            int x = int.Parse(parts[0], CultureInfo.InvariantCulture);
            int y = int.Parse(parts[1], CultureInfo.InvariantCulture);
            int w = int.Parse(parts[2], CultureInfo.InvariantCulture);
            int h = int.Parse(parts[3], CultureInfo.InvariantCulture);

            // Only restore onto a monitor that still exists: a rectangle that no longer
            // touches any display (monitor unplugged, resolution changed) falls back to the default.
            area = DisplayArea.GetFromRect(new RectInt32(x, y, w, h), DisplayAreaFallback.None);
            if (area is not null)
            {
                // Move onto the saved monitor first (its work area's corner, so the window is
                // wholly on it, even when the saved rectangle started on a neighbour): the window
                // is created on the primary one, and arriving on a monitor with another DPI scales
                // the window (WM_DPICHANGED). Doing that in the same MoveAndResize as the size
                // would scale the saved size too, so the window grew by the DPI ratio on every
                // start. The size is then set at the target DPI.
                var wa = area.WorkArea;
                aw.Move(new PointInt32(wa.X, wa.Y));
                UpdateMinimumSize();
                // not Math.Clamp: it throws when the minimum is larger than a small work area
                w = Math.Min(Math.Max(w, (int)(MinWidthDip * Scale)), wa.Width);
                h = Math.Min(Math.Max(h, (int)(MinHeightDip * Scale)), wa.Height);
                x = Math.Clamp(x, wa.X, wa.X + wa.Width - w);
                y = Math.Clamp(y, wa.Y, wa.Y + wa.Height - h);
                var target = new RectInt32(x, y, w, h);
                aw.MoveAndResize(target);
                if (aw.Size.Width != w || aw.Size.Height != h)
                {
                    aw.MoveAndResize(target); // the DPI changed after all: set it again at the new one
                }
            }
        }
        if (area is null)
        {
            var wa = DisplayArea.GetFromWindowId(aw.Id, DisplayAreaFallback.Primary).WorkArea;
            int w = Math.Min((int)(1280 * Scale), wa.Width);
            int h = Math.Min((int)(800 * Scale), wa.Height);
            aw.MoveAndResize(new RectInt32(wa.X + (wa.Width - w) / 2, wa.Y + (wa.Height - h) / 2, w, h));
        }
        else if (SafeSettingsGet("gui.window_maximized") == "1" && aw.Presenter is OverlappedPresenter op)
        {
            op.Maximize(); // the saved rectangle above is the restored size
        }
    }

    /// <summary>
    /// Saves the restored (normal) rectangle plus whether the window is maximised. While
    /// maximised the rectangle from the last restored state is kept, so un-maximising later
    /// returns to the user's size. Minimised: nothing to learn, keep the previous values.
    /// </summary>
    private void SaveWindowGeometry()
    {
        if (AppWindow.Presenter is not OverlappedPresenter op)
        {
            return;
        }
        try
        {
            switch (op.State)
            {
                case OverlappedPresenterState.Restored:
                    var p = AppWindow.Position;
                    var s = AppWindow.Size;
                    SafeSettingsSet("gui.window", string.Create(CultureInfo.InvariantCulture, $"{p.X},{p.Y},{s.Width},{s.Height}"));
                    SafeSettingsSet("gui.window_maximized", "0");
                    break;
                case OverlappedPresenterState.Maximized:
                    SafeSettingsSet("gui.window_maximized", "1");
                    break;
            }
        }
        catch (Exception)
        {
            // window already gone; keep what was saved before
        }
    }

    private uint _minSizeDpi;

    /// <summary>The minimum size is in pixels: set it again for the window's current DPI (also after moving to another monitor).</summary>
    private void UpdateMinimumSize()
    {
        uint dpi = Win32.GetDpiForWindow(_hwnd);
        if (dpi == _minSizeDpi || AppWindow.Presenter is not OverlappedPresenter op)
        {
            return;
        }
        _minSizeDpi = dpi;
        op.PreferredMinimumWidth = (int)(MinWidthDip * Scale);
        op.PreferredMinimumHeight = (int)(MinHeightDip * Scale);
    }

    private static string SafeSettingsGet(string key)
    {
        try { return Native.SettingsGet(key); } catch (Exception) { return ""; }
    }

    private static void SafeSettingsSet(string key, string value)
    {
        try { Native.SettingsSet(key, value); } catch (Exception) { }
    }

    private void AppWindow_Changed(AppWindow sender, AppWindowChangedEventArgs args)
    {
        if (args.DidPositionChange || args.DidSizeChange)
        {
            UpdateMinimumSize();
        }
        if (args.DidPresenterChange || args.DidSizeChange || args.DidVisibilityChange)
        {
            UpdatePreviewPause();
        }
    }

    /// <summary>No decoding or rendering while minimised or hidden (marvin_preview_enable(false) + parked thread).</summary>
    private void UpdatePreviewPause()
    {
        bool minimized = AppWindow.Presenter is OverlappedPresenter { State: OverlappedPresenterState.Minimized };
        bool hidden = !AppWindow.IsVisible || !PreviewPanel.IsLoaded;
        _preview?.SetPaused(minimized || hidden);
        UpdateIconicThumbnail();
        UpdateMarvinIdle();
    }

    /// <summary>
    /// Minimised with a picture, or with a signal whose picture has not been decoded yet (it was
    /// minimised before the signal came): the taskbar thumbnail shows the video (IconicThumbnail).
    /// Otherwise DWM's own, the window as it was minimised (the no-video card).
    /// </summary>
    private void UpdateIconicThumbnail()
    {
        bool minimized = AppWindow.Presenter is OverlappedPresenter { State: OverlappedPresenterState.Minimized };
        bool active = minimized && !_closing && VM.Session is { IsInvalid: false } && _preview is not null
                      && (_preview.HasFrame || VM.SignalLocked);
        if (active)
        {
            // The shell applies the thumbnail clip to the supplied bitmap too, and gives the thumbnail
            // the clip's shape. So the clip is the whole bitmap: one in window pixels leaves nothing of
            // it (an empty grey box), and without one the thumbnail can get the shape of the window,
            // with the 4:3 bitmap stretched to it.
            _taskbar.SetThumbnailClip((0, 0, _iconicSize.W, _iconicSize.H));
        }
        _iconicThumb.SetActive(active);
        if (!active)
        {
            UpdateThumbnailClip();
        }
    }

    /// <summary>The picture for IconicThumbnail; the clip follows the bitmap's size (it depends on the DPI).</summary>
    private nint RenderIconicThumbnail(int maxWidth, int maxHeight)
    {
        if (_preview is null)
        {
            return 0;
        }
        nint bmp = _preview.RenderThumbnail(maxWidth, maxHeight, out int w, out int h);
        if (bmp != 0 && (w, h) != _iconicSize)
        {
            _iconicSize = (w, h);
            DispatcherQueue.TryEnqueue(UpdateIconicThumbnail); // not from inside the window procedure
        }
        return bmp;
    }

    /// <summary>Marvin animates only while the message box over the preview shows and the window is on screen.</summary>
    private void UpdateMarvinIdle()
    {
        bool minimized = AppWindow.Presenter is OverlappedPresenter { State: OverlappedPresenterState.Minimized };
        bool onScreen = !_closing && !minimized && AppWindow.IsVisible;
        NoVideoMarvin.Active = VM.PreviewBoxVisible && onScreen;
    }

    // ================================================================== startup

    private async void RootGrid_Loaded(object sender, RoutedEventArgs e)
    {
        VM.LoadGlobalSettings();
        UpdateMarvinIdle();

        try
        {
            _preview = new D3DPreview(PreviewPanel, () => VM.Session);
            _preview.Initialize();
        }
        catch (Exception ex)
        {
            _preview = null;
            VM.ShowInfo("Preview unavailable", $"Direct3D 11 could not be initialised: {ex.Message}", 2);
        }

        VM.RefreshDevices();
        if (VM.DevicesPending)
        {
            _selectWhenListed = true; // the device watch reports the first list (OnDevicesChanged)
        }
        else
        {
            SelectStartupDevice();
        }

        _statusTimer.Start();
        _meterTimer.Start();
        SyncKindSelector();
        StartDeviceWatch();

        if (_showHelpOnStart)
        {
            await ShowHelpAsync(null);
        }
        else if (_launchError is not null)
        {
            await ShowHelpAsync(_launchError);
        }
    }

    /// <summary>The device to start with, once the core has listed the devices: launch preset, else last used, else the first usable.</summary>
    private void SelectStartupDevice()
    {
        var preferred = _script is not null ? _scriptDevice : null;
        // Selecting the device loads its own settings; the command-line settings go on top of them.
        VM.SelectedDevice = VM.PickInitialDevice(string.IsNullOrEmpty(preferred) ? null : preferred);
        if (_script is not null)
        {
            VM.ApplyScriptSettings(in _scriptSettings);
        }
        _startupDone = true;
        OpenSelectedIfNeeded();
    }

    private void OpenSelectedIfNeeded()
    {
        if (!_startupDone || VM.IsCapturing)
        {
            return;
        }
        var dev = VM.SelectedDevice;
        if (dev is null || dev.Id == _openedDeviceId)
        {
            return;
        }
        _preview?.ResetFrameState();
        bool ok = VM.OpenSelectedDevice();
        _openedDeviceId = ok ? dev.Id : null;
        if (ok)
        {
            // Re-read the list so this device's badge flips to "Open" (OPEN_HERE).
            VM.RefreshDevices();
            _preview?.Wake();
            UpdatePreviewPause();
        }
    }

    // ================================================================== command line

    private void ParseCommandLine()
    {
        // Whole argv; the core's parser wants it without the program name. No arguments at all
        // is a normal start (the core would answer that with its help text).
        var args = Environment.GetCommandLineArgs().Skip(1).ToArray();
        if (args.Length == 0)
        {
            return;
        }
        if (args.Any(a => a is "/?" or "-?"))
        {
            _showHelpOnStart = true;
            return;
        }

        var st = Native.ScriptParse(args, out var script, out var err);
        if (st != MarvinStatus.Ok || script is null)
        {
            _launchError = string.IsNullOrEmpty(err) ? Native.StrError(st) : err;
            return;
        }
        if (Native.ScriptHelpRequested(script))
        {
            script.Dispose();
            _showHelpOnStart = true;
            return;
        }
        _script = script;
        if (Native.ScriptDebug(script) && ConsoleOutput.Enabled)
        {
            Native.SetLogLevel(0); // ConsoleOutput mirrors the core's debug lines
        }
        // --device may be a recording to replay: the core lists it as "replay:<name>" once registered
        _scriptDevice = Native.ScriptDevice(script);
        if (_scriptDevice.Length > 0 && System.IO.File.Exists(_scriptDevice))
        {
            Native.SetReplayFile(_scriptDevice);
            _scriptDevice = "replay:" + System.IO.Path.GetFileName(_scriptDevice);
        }
        _scriptSettings = Native.ScriptSettings(script);
        _pendingScript = Native.ScriptNeedsSession(script);
    }

    private void RunPendingScriptIfReady()
    {
        if (_pendingScript && _script is not null && VM.Session is { IsInvalid: false } && VM.SessionState == MarvinState.Ready)
        {
            _pendingScript = false;
            _scriptRunning = VM.RunScript(_script) == MarvinStatus.Ok;
        }
    }

    // ================================================================== polling

    private void OnStatusTick()
    {
        Native.UiHeartbeat(true); // the core logs when the UI thread stops coming back here
        VM.PreviewFailed = _preview is { Failed: true };
        VM.Tick();

        bool hasVideo = VM.Session is { IsInvalid: false } && _preview is not null &&
                        _preview.LastFrameTick != 0 && Environment.TickCount64 - _preview.LastFrameTick < 1000;
        if (VM.PreviewHasVideo != hasVideo)
        {
            VM.PreviewHasVideo = hasVideo;
        }

        TrackPreviewAspect();
        RunPendingScriptIfReady();
        UpdateTaskbar();
        UpdateKeepAwake();
        _sessionEnd.SetBusy(VM.IsCapturing);

        if (_finalizingForClose && VM.SessionState is MarvinState.Ready or MarvinState.Error or MarvinState.Closed)
        {
            if (_quitEndError is not null)
            {
                // the capture ended with an error (a file not written completely): stay open and say so
                string text = _quitEndError;
                _quitEndError = null;
                _finalizingForClose = false;
                FinalizingOverlay.Visibility = Visibility.Collapsed;
                _ = ShowCaptureStoppedAsync(text, _quitEndFile);
            }
            else
            {
                FinishClose();
            }
        }
    }

    // ================================================================== preview frame fit

    private int _fitDarNum = 4, _fitDarDen = 3;

    private void PreviewHost_SizeChanged(object sender, SizeChangedEventArgs e)
    {
        UpdatePreviewFrame();
        DispatcherQueue.TryEnqueue(UpdateThumbnailClip); // after the layout pass that applies the new frame size
    }

    /// <summary>
    /// Sizes PreviewFrame (swap chain panel + no-video overlay) to the largest
    /// rectangle of the picture's display aspect that fits the preview area
    /// (marvin_fit_rect, in DIPs), centred. The swap chain then fills its panel,
    /// so there are no drawn black bars; the window background shows around it.
    /// </summary>
    private void UpdatePreviewFrame()
    {
        int w = (int)PreviewHost.ActualWidth, h = (int)PreviewHost.ActualHeight;
        if (w <= 0 || h <= 0)
        {
            return;
        }
        Native.FitRect(_fitDarNum, _fitDarDen, w, h, out _, out _, out int rw, out int rh);
        PreviewFrame.Width = Math.Max(1, rw);
        PreviewFrame.Height = Math.Max(1, rh);
    }

    /// <summary>Follow the aspect of what is actually shown (frame DAR, override applied).</summary>
    private void TrackPreviewAspect()
    {
        int num = 4, den = 3;
        if (_preview is not null && _preview.FrameDarNum > 0 && _preview.FrameDarDen > 0 && VM.PreviewHasVideo)
        {
            num = _preview.FrameDarNum;
            den = _preview.FrameDarDen;
        }
        else if (VM.ActiveAspect == MarvinAspect.Aspect16x9)
        {
            num = 16; den = 9;
        }
        if (num != _fitDarNum || den != _fitDarDen)
        {
            _fitDarNum = num;
            _fitDarDen = den;
            UpdatePreviewFrame();
        }
    }

    /// <summary>
    /// Device list updates without polling: a background thread blocks in
    /// marvin_devices_wait (plug/unplug, or another window taking or releasing a
    /// device) and hands each change to the UI thread.
    /// </summary>
    private void StartDeviceWatch()
    {
        _deviceWatch = new Thread(() =>
        {
            while (!_closing)
            {
                int r = Native.DevicesWait(60_000);
                if (_closing)
                {
                    break;
                }
                if (r < 0)
                {
                    Thread.Sleep(2000); // no notifications available: fall back to a slow rescan
                }
                if (r != 0)
                {
                    DispatcherQueue.TryEnqueue(() => OnDevicesChanged());
                }
            }
        })
        { IsBackground = true, Name = "Device watch" };
        _deviceWatch.Start();
    }

    /// <param name="sessionFailed">Called because the open session went to ERROR (not by a
    /// device-list change): it is only dropped if its device has gone from the list.</param>
    private void OnDevicesChanged(bool sessionFailed = false)
    {
        if (_closing)
        {
            return;
        }
        VM.RefreshDevices();
        if (_selectWhenListed)
        {
            if (!VM.DevicesPending)
            {
                _selectWhenListed = false;
                SelectStartupDevice();
            }
            return;
        }

        // The open device was unplugged: drop the session (a running capture
        // ends with an error from the core and is finalised by it; the core's
        // ERROR state can arrive before or after this list change, so it triggers
        // this too, else a replug of the same device would keep the dead session).
        // After a device-list change a session in ERROR is dropped even if its device is
        // still listed (replugged), so the device is opened afresh.
        bool dead = !sessionFailed && VM.SessionState == MarvinState.Error;
        if (_openedDeviceId is not null && !VM.IsCapturing &&
            (dead || VM.Devices.All(d => d.Id != _openedDeviceId)))
        {
            VM.CloseSession();
            _openedDeviceId = null;
            _preview?.ResetFrameState();
        }
        // Nothing open (none connected before, or the previous one went away): the core picks (the one
        // used last time if it is free, else the first usable one, and says so).
        if (VM.SelectedDevice is null || _openedDeviceId is null)
        {
            VM.SelectedDevice = VM.PickInitialDevice(null);
        }
        OpenSelectedIfNeeded();
    }

    /// <summary>Selects the DV / HDV options tab that the view model says is current.</summary>
    private void SyncKindSelector()
    {
        int i = Math.Clamp(VM.SelectedKindTabIndex, 0, KindSelector.Items.Count - 1);
        if (!ReferenceEquals(KindSelector.SelectedItem, KindSelector.Items[i]))
        {
            KindSelector.SelectedItem = KindSelector.Items[i];
        }
    }

    /// <summary>
    /// Taskbar progress: the core picks mode and fraction from the status; an error
    /// InfoBar that is still open (device / capture failure) shows red until dismissed.
    /// </summary>
    private void UpdateTaskbar()
    {
        // Red only for an error condition: not for a stale error bar that was already showing when a
        // capture ended normally (user stop, no-signal timeout, time limit, end of tape).
        if (VM.InfoOpen && VM.InfoSeverity == 3 && VM.InfoMessage != _normalEndInfoMessage)
        {
            _taskbar.SetProgress(MarvinProgressMode.Error, 1);
        }
        else
        {
            _taskbar.SetProgress(VM.TaskbarMode, VM.TaskbarFraction);
        }
        _taskbar.SetCapturing(VM.IsCapturing);
        _taskbar.SetControls(VM.TaskbarStartEnabled, VM.TaskbarStopEnabled);
        UpdateThumbnailClip();
        UpdateIconicThumbnail();

        // Off for now: a notification tells it instead (NotifyCaptureEnded).
        // A capture that ended or failed while the window is in the background: flash its taskbar button.
        // if (_wasCapturing && !VM.IsCapturing && !_finalizingForClose && !_closing)
        // {
        //     _taskbar.FlashIfInBackground();
        // }
        // _wasCapturing = VM.IsCapturing;
    }

    // private bool _wasCapturing;

    /// <summary>
    /// A capture ended while the window is in the background: a desktop notification (the core's text).
    /// Also for a command line's captures; not while closing.
    /// </summary>
    private void NotifyCaptureEnded()
    {
        if (_closing || _finalizingForClose || VM.Session is not { } session ||
            Win32.GetForegroundWindow() == _hwnd)
        {
            return;
        }
        if (Native.CaptureEndNotification(session) is { } n)
        {
            _notifier.Show(n.Title, n.Body, n.SavedFile);
        }
    }

    /// <summary>The end text of a capture that failed while the window was finalising it for quitting.</summary>
    private string? _quitEndError;
    private string _quitEndFile = "";

    /// <summary>The error bar's text that was open when the last capture ended normally; it does not turn the taskbar red.</summary>
    private string? _normalEndInfoMessage;

    private bool _taskbarStartBusy;

    /// <summary>Thumbnail "Start capture": exactly the in-window start (checks, dialogs), for the current mode.</summary>
    private async Task TaskbarStartAsync()
    {
        if (_taskbarStartBusy || !VM.TaskbarStartEnabled)
        {
            return;
        }
        _taskbarStartBusy = true; // a double click must not queue a second start behind a dialog
        try
        {
            CommitFocusedNumberBox();
            await StartCaptureAsync(playFirst: false);
        }
        finally
        {
            _taskbarStartBusy = false;
        }
    }

    /// <summary>
    /// A NumberBox applies a typed value on Enter or focus loss; a click on the thumbnail button
    /// moves no focus, so the idle / duration limit would still be the old one when the capture starts.
    /// </summary>
    private void CommitFocusedNumberBox()
    {
        if (Content?.XamlRoot is not { } xr || FocusManager.GetFocusedElement(xr) is not TextBox tb)
        {
            return;
        }
        for (DependencyObject? d = tb; d is not null; d = VisualTreeHelper.GetParent(d))
        {
            if (d is NumberBox nb)
            {
                if (double.TryParse(tb.Text, NumberStyles.Float, CultureInfo.CurrentCulture, out var v))
                {
                    nb.Value = Math.Clamp(Math.Round(v), nb.Minimum, nb.Maximum);
                }
                return;
            }
        }
    }

    /// <summary>Thumbnail "Stop capture": stops the way the capture was started.</summary>
    private void TaskbarStop()
    {
        if (VM.TaskbarStopEnabled)
        {
            VM.StopCaptureAsStarted();
        }
    }

    /// <summary>
    /// The taskbar thumbnail shows only the video area (ITaskbarList3::SetThumbnailClip, client
    /// pixels), or the whole window when no preview area is visible. Always 4:3, the shape of the
    /// thumbnail slot (the shell stretches another shape): a 16:9 picture is cropped at the sides.
    /// Without video a 4:3 piece of the preview centred on the message box. Cheap: the shell
    /// is only called when the rectangle changes. While the window supplies the thumbnail the clip
    /// belongs to that bitmap (UpdateIconicThumbnail).
    /// </summary>
    private void UpdateThumbnailClip()
    {
        if (_iconicThumb.IsActive)
        {
            return;
        }
        (int, int, int, int)? clip = null;
        var xr = RootGrid.XamlRoot;
        if (xr is not null && PreviewFrame.Visibility == Visibility.Visible
            && PreviewFrame.ActualWidth >= 1 && PreviewFrame.ActualHeight >= 1)
        {
            double s = xr.RasterizationScale;
            var p = PreviewFrame.TransformToVisual(RootGrid).TransformPoint(new Windows.Foundation.Point(0, 0));
            double x0 = p.X, y0 = p.Y, x1 = p.X + PreviewFrame.ActualWidth, y1 = p.Y + PreviewFrame.ActualHeight;
            if (!VM.PreviewHasVideo && VM.PreviewBoxVisible && PreviewBox.ActualWidth >= 1 && PreviewBox.ActualHeight >= 1)
            {
                // a 4:3 piece of the preview centred on the box, moved inside the preview
                const double pad = 16;
                var c = PreviewBox.TransformToVisual(RootGrid).TransformPoint(new Windows.Foundation.Point(0, 0));
                double w = PreviewBox.ActualWidth + 2 * pad, h = w * 3 / 4;
                if (h < PreviewBox.ActualHeight + 2 * pad)
                {
                    h = PreviewBox.ActualHeight + 2 * pad;
                    w = h * 4 / 3;
                }
                double cx = c.X + PreviewBox.ActualWidth / 2, cy = c.Y + PreviewBox.ActualHeight / 2;
                double bl = Math.Clamp(cx - w / 2, x0, Math.Max(x0, x1 - w)), bt = Math.Clamp(cy - h / 2, y0, Math.Max(y0, y1 - h));
                x0 = bl; y0 = bt;
                x1 = Math.Min(x1, bl + w); y1 = Math.Min(y1, bt + h);
            }
            // 4:3: crop the wider side, centred
            double cw43 = x1 - x0, ch43 = y1 - y0;
            if (cw43 > ch43 * 4 / 3)
            {
                double cut = (cw43 - ch43 * 4 / 3) / 2;
                x0 += cut; x1 -= cut;
            }
            else if (ch43 > cw43 * 3 / 4)
            {
                double cut = (ch43 - cw43 * 3 / 4) / 2;
                y0 += cut; y1 -= cut;
            }
            int l = (int)Math.Round(x0 * s), t = (int)Math.Round(y0 * s);
            int r = (int)Math.Round(x1 * s), b = (int)Math.Round(y1 * s);
            int cw = (int)Math.Round(RootGrid.ActualWidth * s), ch = (int)Math.Round(RootGrid.ActualHeight * s);
            l = Math.Clamp(l, 0, cw); r = Math.Clamp(r, 0, cw);
            t = Math.Clamp(t, 0, ch); b = Math.Clamp(b, 0, ch);
            if (r > l && b > t)
            {
                clip = (l, t, r, b);
            }
        }
        _taskbar.SetThumbnailClip(clip);
    }

    /// <summary>Keeps the machine from sleeping mid-capture; released as soon as capture ends.</summary>
    private void UpdateKeepAwake()
    {
        if (VM.IsCapturing && !_keepingAwake)
        {
            Win32.SetThreadExecutionState(Win32.ES_CONTINUOUS | Win32.ES_SYSTEM_REQUIRED);
            _keepingAwake = true;
        }
        else if (!VM.IsCapturing && _keepingAwake)
        {
            Win32.SetThreadExecutionState(Win32.ES_CONTINUOUS);
            _keepingAwake = false;
        }
    }

    private bool _statusFitQueued;

    private void StatusBar_SizeChanged(object sender, SizeChangedEventArgs e) => FitStatusBar();

    /// <summary>
    /// Keeps the one-line status bar inside the window: shows the items the state calls for
    /// (deck only on DV/HDV, storage only with disk info), then, while they do not fit next to the
    /// file text's minimum width, drops the lowest-priority one: the free-space part of storage,
    /// recording date, frames, storage, time, deck. The file text trims on its own.
    /// </summary>
    private void FitStatusBar()
    {
        bool deck = VM.IsDvInput, storage = VM.HasDiskInfo;
        StatusDeckHost.Visibility = deck ? Visibility.Visible : Visibility.Collapsed;
        StatusStorageHost.Visibility = storage ? Visibility.Visible : Visibility.Collapsed;
        StatusFramesHost.Visibility = StatusTimeHost.Visibility = Visibility.Visible;
        StatusFreeHost.Visibility = Visibility.Visible;
        StatusDateHost.Visibility = HasText(VM.RecDateText);

        double avail = StatusBar.ActualWidth - StatusBar.Padding.Left - StatusBar.Padding.Right - 80;
        if (avail <= 0) return;
        FrameworkElement[] hosts = { StatusDeckHost, StatusDateHost, StatusTimeHost, StatusSignalHost, StatusFramesHost,
                                     StatusStorageHost, StatusMeters, StatusMute };
        double Need()
        {
            double sum = 0;
            foreach (var h in hosts)
            {
                if (h.Visibility == Visibility.Collapsed) continue;
                h.Measure(new Windows.Foundation.Size(double.PositiveInfinity, double.PositiveInfinity));
                sum += h.DesiredSize.Width;
            }
            return sum;
        }
        Action[] drops =
        {
            () => StatusFreeHost.Visibility = Visibility.Collapsed,
            () => StatusDateHost.Visibility = Visibility.Collapsed,
            () => StatusFramesHost.Visibility = Visibility.Collapsed,
            () => StatusStorageHost.Visibility = Visibility.Collapsed,
            () => StatusTimeHost.Visibility = Visibility.Collapsed,
            () => StatusDeckHost.Visibility = Visibility.Collapsed,
        };
        foreach (var drop in drops)
        {
            if (Need() <= avail) break;
            drop();
        }
    }

    /// <summary>The status text: the saved file in its folder, once a capture has saved one.</summary>
    private void StatusFile_Tapped(object sender, Microsoft.UI.Xaml.Input.TappedRoutedEventArgs e)
    {
        if (VM.SavedFilePath.Length > 0)
        {
            ShowInFolder(VM.SavedFilePath);
        }
    }

    // The preview box's text: centred on one line, left-aligned when it wraps. BaselineOffset follows
    // the text scale, and two of them are more than one line and less than two.
    private void NoVideoText_SizeChanged(object sender, SizeChangedEventArgs e)
    {
        var text = (TextBlock)sender;
        text.TextAlignment = e.NewSize.Height > 2 * text.BaselineOffset ? TextAlignment.Left : TextAlignment.Center;
    }

    private void ShowSavedFile_Click(object sender, RoutedEventArgs e) => ShowInFolder(VM.SavedFilePath);

    /// <summary>The storage item: the output folder, with the saved file selected if there is one.</summary>
    private void StatusStorage_Tapped(object sender, Microsoft.UI.Xaml.Input.TappedRoutedEventArgs e)
    {
        string dir = VM.IsDvInput ? VM.DvOutputDir : VM.AnalogOutputDir;
        ShowInFolder(VM.SavedFilePath.Length > 0 ? VM.SavedFilePath : dir);
    }

    /// <summary>The last file of the capture that just ended, "" for none (from the end status: the session
    /// itself may be on its way out, e.g. after an unplug).</summary>
    private string LastSavedFile() =>
        VM.Session is { } s && Native.CaptureEndNotification(s) is { } n ? n.SavedFile : "";

    private async Task ShowCaptureStoppedAsync(string text, string savedFile)
    {
        if (await ShowDialogAsync("Capture stopped", text, savedFile.Length > 0 ? "Show in folder" : null, "OK")
            == ContentDialogResult.Primary)
        {
            ShowInFolder(savedFile);
        }
    }

    /// <summary>Explorer on a file's folder with the file selected, or on a folder; a path that is gone: its folder.</summary>
    private void ShowInFolder(string path)
    {
        try
        {
            string full = Path.GetFullPath(path); // backslashes only: explorer does not take "/" in /select
            string? dir = Directory.Exists(full) ? full : Path.GetDirectoryName(full);
            if (!File.Exists(full) && !Directory.Exists(dir))
            {
                VM.ShowInfo("Could not open the folder", $"{dir ?? full} does not exist.", 2);
                return;
            }
            // explorer parses its own command line: the raw string, not ArgumentList's quoting
            var args = File.Exists(full) ? $"/select,\"{full}\"" : $"\"{dir}\"";
            Process.Start(new ProcessStartInfo("explorer.exe", args) { UseShellExecute = false });
        }
        catch (Exception ex)
        {
            VM.ShowInfo("Could not open the folder", ex.Message, 3);
        }
    }

    private void StatusFrames_Tapped(object sender, Microsoft.UI.Xaml.Input.TappedRoutedEventArgs e) =>
        VM.UserRequestedCounterReset();

    private void StatusDeck_Tapped(object sender, Microsoft.UI.Xaml.Input.TappedRoutedEventArgs e) =>
        VM.UserRequestedDeckLearnedReset();

    private void QueueStatusFit()
    {
        if (_statusFitQueued) return;
        _statusFitQueued = true;
        DispatcherQueue.TryEnqueue(() => { _statusFitQueued = false; FitStatusBar(); });
    }

    private void VM_PropertyChanged(object? sender, PropertyChangedEventArgs e)
    {
        switch (e.PropertyName)
        {
            case nameof(MainViewModel.SizeText):
            case nameof(MainViewModel.StorageFreeText):
            case nameof(MainViewModel.FramesTotalText):
            case nameof(MainViewModel.StatusTimeText):
            case nameof(MainViewModel.RecDateText):
            case nameof(MainViewModel.SignalLocked):
            case nameof(MainViewModel.SignalLockText):
            case nameof(MainViewModel.SignalTypeText):
            case nameof(MainViewModel.DeckStateText):
            case nameof(MainViewModel.IsDvInput):
            case nameof(MainViewModel.HasDiskInfo):
                QueueStatusFit();
                break;
            case nameof(MainViewModel.WindowTitle):
                Title = VM.WindowTitle;
                break;
            case nameof(MainViewModel.SessionStateText):
                // Announce state changes (not the 10 Hz counter updates) to screen readers.
                Microsoft.UI.Xaml.Automation.Peers.FrameworkElementAutomationPeer.FromElement(StatusBarText)?
                    .RaiseAutomationEvent(Microsoft.UI.Xaml.Automation.Peers.AutomationEvents.LiveRegionChanged);
                break;
            case nameof(MainViewModel.SelectedDevice):
                // null shows up transiently while the list is rebuilt; never close on it.
                if (VM.SelectedDevice is not null)
                {
                    OpenSelectedIfNeeded();
                }
                break;
            case nameof(MainViewModel.SessionState):
                if (VM.SessionState == MarvinState.Error)
                {
                    // e.g. the device was unplugged during a capture (the core finalised the
                    // files and reported the stop): release the dead session if its device is gone.
                    DispatcherQueue.TryEnqueue(() => OnDevicesChanged(sessionFailed: true));
                }
                break;
            case nameof(MainViewModel.PreviewBoxVisible):
                UpdateMarvinIdle();
                break;
            case nameof(MainViewModel.IsCapturing):
                _dvView.IsEditable = _hdvView.IsEditable = VM.IsIdle;
                if (!VM.IsCapturing && VM.SessionState == MarvinState.Error)
                {
                    // The ERROR state came by event while the capture still counted as running, which
                    // skipped the release of the dead session: do it now that the capture is over.
                    DispatcherQueue.TryEnqueue(() => OnDevicesChanged(sessionFailed: true));
                }
                break;
            case nameof(MainViewModel.SelectedKindTabIndex):
                SyncKindSelector(); // the detected stream switched DV <-> HDV
                break;
        }
    }

    private void VM_EngineEvent(object? sender, EngineEventArgs e)
    {
        if (e.Kind == MarvinEventKind.Done)
        {
            _scriptRunning = false;
            if (_script is not null && Native.ScriptExitWhenDone(_script) && !_closing)
            {
                // --exit-when-done: leave with the script's exit code (docs/cli.md)
                Environment.ExitCode = e.A;
                _allowClose = true;
                // not inside the event drain: closing releases the session, and the events queued
                // behind this one are still to be handled by the same tick
                DispatcherQueue.TryEnqueue(() => Close());
                return;
            }
        }
        // A capture that ended abnormally (device or camera gone, disk full, write error):
        // a dialog, with how much was captured. A normal end (limit, end of tape) only goes to
        // the status bar (MainViewModel.ApplyStatus). Not while closing or running unattended
        // command-line actions.
        if (e.Kind == MarvinEventKind.CaptureEnded)
        {
            NotifyCaptureEnded();
            _normalEndInfoMessage = !Native.StopReasonAbnormal((MarvinStopReason)e.A) && VM.InfoOpen ? VM.InfoMessage : null;
        }
        if (e.Kind == MarvinEventKind.CaptureEnded && Native.StopReasonAbnormal((MarvinStopReason)e.A) &&
            !_closing && !_finalizingForClose && !_scriptRunning)
        {
            _ = ShowCaptureStoppedAsync(e.Text, LastSavedFile());
        }
        else if (e.Kind == MarvinEventKind.CaptureEnded && Native.StopReasonAbnormal((MarvinStopReason)e.A) &&
                 _finalizingForClose && !_closing)
        {
            _quitEndError = e.Text; // shown instead of quitting (OnStatusTick)
            _quitEndFile = LastSavedFile();
        }
        // A capture that received no video at all (an empty tape): no file was written. A
        // warning bar; a command-line script reports it itself through its exit code (Done).
        if (e.Kind == MarvinEventKind.NoVideo && !_closing && !_finalizingForClose && !_scriptRunning)
        {
            VM.ShowInfo("No video received", e.Text, 2);
        }
    }

    // ================================================================== devices

    private void DeviceCombo_DropDownOpened(object sender, object e) => VM.RefreshDevices();

    // ================================================================== deck

    private void Deck_Click(object sender, RoutedEventArgs e)
    {
        if (sender is not ToggleButton b)
        {
            return;
        }
        var cmd = (string)b.Tag switch
        {
            "Rew" => MarvinDeckCmd.Rew,
            "Play" => MarvinDeckCmd.Play,
            "Ff" => MarvinDeckCmd.Ff,
            _ => MarvinDeckCmd.Stop,
        };
        VM.UserRequestedDeck(cmd);

        // A click toggles the button locally; the checked state belongs to the
        // deck's reported transport mode, so put it back and let the status poll
        // move it when the deck actually changes mode.
        b.IsChecked = cmd switch
        {
            MarvinDeckCmd.Rew => VM.IsRewChecked,
            MarvinDeckCmd.Play => VM.IsPlayChecked,
            MarvinDeckCmd.Ff => VM.IsFfChecked,
            _ => VM.IsStopChecked,
        };
    }

    /// <summary>The playback speed menu's items, from the core; made once, before it can open.</summary>
    private void BuildSpeedMenu()
    {
        for (int i = 0; i < Native.DeckSpeedCount(); i++)
        {
            if (Native.DeckSpeedStartsGroup(i))
            {
                SpeedMenu.Items.Add(new MenuFlyoutSeparator());
            }
            int speed = i;
            var item = new MenuFlyoutItem { Text = Native.DeckSpeedLabel(i), Tag = i };
            item.Click += (_, _) => VM.UserRequestedDeckSpeed(speed);
            SpeedMenu.Items.Add(item);
        }
    }

    /// <summary>Greys out the speeds this deck does not have, and says how fast the slow ones are.</summary>
    private void SpeedMenu_Opening(object? sender, object e)
    {
        foreach (var entry in SpeedMenu.Items)
        {
            if (entry is MenuFlyoutItem { Tag: int i } item)
            {
                item.IsEnabled = VM.DeckSpeedAllowed(i);
                item.Text = VM.DeckSpeedLabel(i);
            }
        }
    }

    private async void Eject_Click(object sender, RoutedEventArgs e)
    {
        if (SafeSettingsGet("gui.confirm_eject") != "0")
        {
            var again = new CheckBox { Content = "Don't ask again", Margin = new Thickness(0, 12, 0, 0) };
            var panel = new StackPanel();
            panel.Children.Add(new TextBlock
            {
                Text = "This will attempt to eject the tape. If your deck or camcorder has a manually operated cassette compartment cover, open it first. Not all cameras or decks support this.",
                TextWrapping = TextWrapping.Wrap,
            });
            panel.Children.Add(again);
            var r = await ShowDialogAsync("Eject the cassette?", panel, "Eject", "Cancel");
            if (r != ContentDialogResult.Primary)
            {
                return;
            }
            if (again.IsChecked == true)
            {
                SafeSettingsSet("gui.confirm_eject", "0");
            }
        }
        VM.UserRequestedDeck(MarvinDeckCmd.Eject);
    }

    private void KindSelector_SelectionChanged(SelectorBar sender, SelectorBarSelectionChangedEventArgs args)
    {
        VM.SelectedKindTabIndex = Math.Max(0, sender.Items.IndexOf(sender.SelectedItem));
    }

    // ================================================================== capture

    private async void Capture_Click(object sender, RoutedEventArgs e)
    {
        if (VM.IsCapturing)
        {
            // DV/HDV "Manual capture" button while recording: stop, leave the tape running.
            // (The analog Capture button shares this handler; there is no deck then.)
            VM.StopCapture(stopDeck: false);
            return;
        }
        await StartCaptureAsync(playFirst: false);
    }

    private async void PlayAndCapture_Click(object sender, RoutedEventArgs e)
    {
        if (VM.IsCapturing)
        {
            // The same button is "Stop capture & stop tape" while recording.
            VM.StopCapture(stopDeck: true);
            return;
        }
        // start_deck = 1: the core sends PLAY first, then starts the writer
        // (and stops the deck again when this capture stops).
        await StartCaptureAsync(playFirst: true);
    }

    private async Task StartCaptureAsync(bool playFirst)
    {
        var path = VM.IsDvInput ? VM.DvOutputPath : VM.AnalogOutputPath;
        if (string.IsNullOrWhiteSpace(path))
        {
            VM.ShowInfo("No output file", "Choose where to save the capture first.", 2);
            return;
        }

        // marvin_check_output sees only the combined path: a name with a folder or drive in it is caught here
        var nameError = Native.ValidateOutputName(VM.IsDvInput ? VM.DvName : VM.AnalogName);
        if (nameError != null)
        {
            VM.ShowInfo("Invalid file name", nameError, 3);
            return;
        }

        // the option fields are fixed-size and would cut a longer path or title silently
        var lengthError = Native.CheckTextLengths(path, VM.IsDvInput ? VM.DvName : VM.AnalogName);
        if (lengthError != null)
        {
            VM.ShowInfo("Invalid file name", lengthError, 3);
            return;
        }

        // "Play and capture" = rewind to the start of the tape, play, record.
        var opts = VM.BuildCaptureOpts(startDeck: playFirst, rewindFirst: playFirst);
        var st = VM.CheckOutput(in opts, out var check);
        if (st == MarvinStatus.ErrArg && !string.IsNullOrEmpty(check.Message))
        {
            VM.ShowInfo("Invalid file name", check.Message, 3);
            return;
        }
        if (st != MarvinStatus.Ok)
        {
            VM.ShowInfo(st == MarvinStatus.ErrCodec ? "Can't capture in this format" : "Can't capture to this location", string.IsNullOrEmpty(check.Message) ? Native.ErrorText(st) : check.Message, 3);
            return;
        }

        // everything the core found in one question; a taken name has its own below
        if (Native.OutputQuestion(in check) is { } q
            && await ShowDialogAsync(q.Title, q.Text, "Capture anyway", "Cancel") != ContentDialogResult.Primary)
        {
            return;
        }

        bool overwrite = false;
        if (check.Collision != 0)
        {
            var r = await ShowDialogAsync("Replace existing file?",
                $"{check.FirstPath}\n\nalready exists. Do you want to overwrite it?",
                "Overwrite", "Cancel");
            if (r != ContentDialogResult.Primary)
            {
                return;
            }
            overwrite = true;
        }

        VM.StartCapture(in opts, overwrite);
    }

    private async void Browse_Click(object sender, RoutedEventArgs e)
    {
        bool analog = (string)((FrameworkElement)sender).Tag == "analog";
        var picker = new FolderPicker();
        WinRT.Interop.InitializeWithWindow.Initialize(picker, _hwnd);
        picker.SuggestedStartLocation = PickerLocationId.VideosLibrary;
        picker.FileTypeFilter.Add("*");

        Windows.Storage.StorageFolder? folder;
        try
        {
            folder = await picker.PickSingleFolderAsync();
        }
        catch (Exception ex)
        {
            VM.ShowInfo("Could not open the folder dialog", ex.Message, 3);
            return;
        }
        if (folder is null)
        {
            return;
        }

        if (analog)
        {
            VM.AnalogOutputDir = folder.Path;
        }
        else
        {
            VM.DvOutputDir = folder.Path;
        }
    }

    // ================================================================== menu

    /// <summary>"Relabel device": a name for the selected unit, shown in the list in place of its serial
    /// (stored in this computer's settings by the core, marvin_device_label_set).</summary>
    private async void RelabelDevice_Click(object sender, RoutedEventArgs e)
    {
        var dev = VM.SelectedDevice;
        if (dev is null)
        {
            return;
        }
        string help, title, fallback, resetHelp;
        try
        {
            help = Native.DeviceLabelHelp();
            title = Native.DeviceLabelTitle();
            resetHelp = Native.DeviceLabelResetHelp();
            fallback = Native.DeviceLabelDefault(dev.Serial, dev.Id);
        }
        catch (Exception)
        {
            return;
        }
        var box = new TextBox
        {
            Text = dev.ShortId,
            PlaceholderText = fallback,
            MaxLength = Native.DeviceLabelMax,
            AcceptsReturn = false,
            TextWrapping = TextWrapping.NoWrap,
        };
        Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(box, "Device label");
        box.Loaded += (_, _) =>
        {
            box.Focus(FocusState.Programmatic);
            box.SelectAll();
        };
        // Undo: puts the serial back (saved as such, that removes the label).
        var reset = new Button
        {
            Content = new FontIcon { Glyph = "\uE7A7", FontSize = 14 },
            VerticalAlignment = VerticalAlignment.Stretch,
        };
        ToolTipService.SetToolTip(reset, resetHelp);
        Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(reset, resetHelp);
        reset.Click += (_, _) =>
        {
            box.Text = fallback;
            box.Focus(FocusState.Programmatic);
            box.SelectAll();
        };
        var row = new Grid { ColumnSpacing = 8 };
        row.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        row.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        Grid.SetColumn(reset, 1);
        row.Children.Add(box);
        row.Children.Add(reset);
        var panel = new StackPanel { Spacing = 12 };
        panel.Children.Add(new TextBlock { Text = help, TextWrapping = TextWrapping.Wrap });
        panel.Children.Add(row);
        if (await ShowDialogAsync(title, panel, "Save", "Cancel") != ContentDialogResult.Primary)
        {
            return;
        }
        var status = Native.DeviceLabelSet(dev.Serial, dev.Id, box.Text);
        if (status != MarvinStatus.Ok)
        {
            VM.ShowInfo("Could not save the label", Native.ErrorText(status), 3);
            return;
        }
        MainViewModel.UpdateJumpList();
        VM.RefreshDevices();
    }

    private void NewWindow_Click(object sender, RoutedEventArgs e)
    {
        var exe = Environment.ProcessPath;
        if (exe is null)
        {
            return;
        }
        try
        {
            Process.Start(new ProcessStartInfo(exe) { UseShellExecute = false });
        }
        catch (Exception ex)
        {
            VM.ShowInfo("Could not open a new window", ex.Message, 3);
        }
    }

    /// <summary>"Open current log file": the core's log file in Notepad++ when installed, else Notepad.</summary>
    private void OpenLogFile_Click(object sender, RoutedEventArgs e)
    {
        var path = Native.LogFilePath();
        if (path is null || !File.Exists(path))
        {
            VM.ShowInfo("No log file", "This window has no log file (it could not be created in %TEMP%).", 2);
            return;
        }
        try
        {
            var editor = FindNotepadPlusPlus() ?? "notepad.exe";
            Process.Start(new ProcessStartInfo(editor) { UseShellExecute = false, ArgumentList = { path } });
        }
        catch (Exception ex)
        {
            VM.ShowInfo("Could not open the log file", ex.Message, 3);
        }
    }

    /// <summary>"Open log folder": Explorer on the log files' folder, the current one selected.</summary>
    private void OpenLogFolder_Click(object sender, RoutedEventArgs e)
    {
        var path = Native.LogFilePath();
        try
        {
            // explorer parses its own command line: the raw string, not ArgumentList's quoting
            var args = path is not null && File.Exists(path)
                ? $"/select,\"{path}\""
                : $"\"{Path.GetTempPath().TrimEnd('\\')}\"";
            Process.Start(new ProcessStartInfo("explorer.exe", args) { UseShellExecute = false });
        }
        catch (Exception ex)
        {
            VM.ShowInfo("Could not open the log folder", ex.Message, 3);
        }
    }

    /// <summary>notepad++.exe from its App Paths entry or install key (both registry views), or the
    /// usual Program Files folders; null when it is not installed.</summary>
    private static string? FindNotepadPlusPlus()
    {
        static string? Exe(string? p) => !string.IsNullOrEmpty(p) && File.Exists(p) ? p : null;
        foreach (var hive in new[] { Microsoft.Win32.RegistryHive.CurrentUser, Microsoft.Win32.RegistryHive.LocalMachine })
        {
            foreach (var view in new[] { Microsoft.Win32.RegistryView.Registry64, Microsoft.Win32.RegistryView.Registry32 })
            {
                try
                {
                    using var root = Microsoft.Win32.RegistryKey.OpenBaseKey(hive, view);
                    using (var k = root.OpenSubKey(@"SOFTWARE\Microsoft\Windows\CurrentVersion\App Paths\notepad++.exe"))
                    {
                        if (Exe((k?.GetValue(null) as string)?.Trim('"')) is { } p) return p;
                    }
                    using (var k = root.OpenSubKey(@"SOFTWARE\Notepad++"))
                    {
                        if (k?.GetValue(null) is string dir && Exe(Path.Combine(dir, "notepad++.exe")) is { } p) return p;
                    }
                }
                catch (Exception)
                {
                    // no access to that key: try the next
                }
            }
        }
        foreach (var pf in new[] { Environment.SpecialFolder.ProgramFiles, Environment.SpecialFolder.ProgramFilesX86 })
        {
            if (Exe(Path.Combine(Environment.GetFolderPath(pf), "Notepad++", "notepad++.exe")) is { } p) return p;
        }
        return null;
    }

    private async void About_Click(object sender, RoutedEventArgs e)
    {
        var appVersion = Native.AppVersion();
        var text = $"MarvinCapture {appVersion} (built {Native.AppBuildDate()})\n" +
                   $"{Native.VersionString()} (API {Native.ApiVersion()})\n\n" +
                   $"{Native.AppAbout()}\n" +
                   "Licensed under the GNU Affero General Public License v3.0.";
        await ShowDialogAsync("About MarvinCapture", text, null, "Close");
    }

    private async void Help_Click(object sender, RoutedEventArgs e) => await ShowHelpAsync(null);

    private async Task ShowHelpAsync(string? error)
    {
        var help = Native.ScriptHelp();
        var body = new StackPanel { Spacing = 12 };
        if (error is not null)
        {
            body.Children.Add(new InfoBar
            {
                IsOpen = true,
                IsClosable = false,
                Severity = InfoBarSeverity.Error,
                Title = "Invalid command line",
                Message = error,
            });
        }
        body.Children.Add(new ScrollViewer
        {
            MaxHeight = 420,
            HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled,
            Content = new TextBlock
            {
                Text = help,
                FontFamily = new FontFamily("Consolas"),
                FontSize = 13,
                IsTextSelectionEnabled = true,
                TextWrapping = TextWrapping.Wrap,
            },
        });
        await ShowDialogAsync("Command-line options", body, null, "Close", wide: true);
    }

    // ================================================================== dialogs

    private Task<ContentDialogResult> ShowDialogAsync(string title, string text, string? primary, string close) =>
        ShowDialogAsync(title, new TextBlock { Text = text, TextWrapping = TextWrapping.Wrap, IsTextSelectionEnabled = true }, primary, close);

    private async Task<ContentDialogResult> ShowDialogAsync(string title, object content, string? primary, string close, bool wide = false)
    {
        // Only one ContentDialog may be open per XamlRoot at a time.
        await _dialogGate.WaitAsync();
        BringToFront(); // a start from the taskbar thumbnail can reach a dialog while the window is behind
        try
        {
            var dlg = new ContentDialog
            {
                XamlRoot = RootGrid.XamlRoot,
                Title = title,
                Content = content,
                CloseButtonText = close,
                DefaultButton = primary is null ? ContentDialogButton.Close : ContentDialogButton.Primary,
                RequestedTheme = RootGrid.ActualTheme,
            };
            if (primary is not null)
            {
                dlg.PrimaryButtonText = primary;
            }
            if (wide)
            {
                // Default ContentDialogMaxWidth (548) clips the fixed-width help text.
                dlg.Resources["ContentDialogMaxWidth"] = 960.0;
            }
            return await dlg.ShowAsync();
        }
        finally
        {
            _dialogGate.Release();
        }
    }

    /// <summary>The user clicked a notification.</summary>
    private void ShowFromNotification()
    {
        if (_closing)
        {
            return;
        }
        BringToFront();
        Win32.SetForegroundWindow(_hwnd);
    }

    private void BringToFront()
    {
        if (Win32.GetForegroundWindow() == _hwnd)
        {
            return;
        }
        if (AppWindow.Presenter is OverlappedPresenter { State: OverlappedPresenterState.Minimized } p)
        {
            p.Restore();
        }
        Activate();
    }

    // ================================================================== close

    private async void AppWindow_Closing(AppWindow sender, AppWindowClosingEventArgs args)
    {
        SaveWindowGeometry();
        if (_allowClose)
        {
            return;
        }
        if (_finalizingForClose)
        {
            args.Cancel = true; // already stopping; the window closes itself when done
            return;
        }
        if (!VM.IsCapturing)
        {
            return; // Closed handler does the cleanup
        }

        args.Cancel = true;
        var r = await ShowDialogAsync("Stop capture and quit?",
            "A capture is running. Stopping finishes the current file safely before the window closes.",
            "Stop and quit", "Keep capturing");
        if (r != ContentDialogResult.Primary || !VM.IsCapturing)
        {
            if (!VM.IsCapturing && r == ContentDialogResult.Primary)
            {
                _allowClose = true;
                Close();
            }
            return;
        }

        _finalizingForClose = true;
        FinalizingOverlay.Visibility = Visibility.Visible;
        VM.StopCapture();
        // OnStatusTick calls FinishClose() once the core reports READY (files finalised).
    }

    private void FinishClose()
    {
        _finalizingForClose = false;
        _allowClose = true;
        Close();
    }

    /// <summary>Stops the timers, then closes the session and waits until it is closed (any capture finalised). Also the forced session end (logoff, shutdown).</summary>
    private void ReleaseSession()
    {
        if (_released)
        {
            return;
        }
        _released = true;
        Native.UiHeartbeat(false);
        _statusTimer.Stop();
        _meterTimer.Stop();
        _closing = true;
        NoVideoMarvin.Active = false;
        Native.DevicesWake();
        _iconicThumb.Dispose();
        _preview?.Dispose();
        _preview = null;
        VM.Dispose();
        // The session is closed on a core thread (marvin_close_async): wait for it, so files are
        // finalised and the device let go before the process ends.
        if (Native.CloseWait(60_000) > 0)
        {
            ConsoleOutput.Write("warning: a device was still being closed when the program ended");
        }
    }

    private void MainWindow_Closed(object sender, WindowEventArgs args)
    {
        SaveWindowGeometry();
        ReleaseSession();
        _sessionEnd.Dispose();
        if (_keepingAwake)
        {
            Win32.SetThreadExecutionState(Win32.ES_CONTINUOUS);
            _keepingAwake = false;
        }
        _taskbar.SetProgress(MarvinProgressMode.None, 0);
        _taskbar.SetCapturing(false);
        _taskbar.Dispose();
    }
}
