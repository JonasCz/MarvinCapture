using System;
using System.Runtime.InteropServices;
using Microsoft.UI.Dispatching;
using PinnacleCapture.Interop;

namespace PinnacleCapture.Controls;

/// <summary>
/// The taskbar thumbnail of the minimised window. Windows draws no minimised window, so the
/// thumbnail would be the picture from the moment of minimising (and the preview is paused then
/// anyway). While minimised with video, the window tells DWM it supplies the thumbnail itself
/// (DWMWA_FORCE_ICONIC_REPRESENTATION); DWM then sends WM_DWMSENDICONICTHUMBNAIL only while the
/// thumbnail is on screen. Each request turns the preview's thumbnail frames on, answers with the
/// newest frame, and ~200 ms later DwmInvalidateIconicBitmaps asks DWM to request again. When the
/// thumbnail is gone the requests stop, and a second without one turns the frames off again: no
/// decoding while nobody looks. Restored, DWM's own live thumbnail is used again.
/// </summary>
public sealed class IconicThumbnail : IDisposable
{
    private const nuint SubclassId = 0x544842; // "THB"
    private const int RefreshMs = 200;
    private const int IdleMs = 1000; // no request for this long: the thumbnail is gone

    private readonly nint _hwnd;
    private readonly Func<int, int, nint> _render;
    private readonly Action<bool> _setLive;
    private readonly Func<string> _renderInfo;
    private readonly DispatcherQueueTimer _timer;
    private const int LoggedRequests = 3; // per showing: the first few failed requests' details go to the log
    private readonly Win32.SubclassProc _proc;
    private readonly nint _procPtr;
    private bool _active;
    private bool _live;
    private long _lastRequest;
    private int _requests; // in this showing, for the log
    private bool _disposed;

    /// <param name="render">Draws the newest frame into a DIB section of at most (width, height); 0 = none. The caller of render deletes it.</param>
    /// <param name="setLive">Turns the preview's frames for the thumbnail on or off.</param>
    /// <param name="renderInfo">What the last render produced, for the log.</param>
    public IconicThumbnail(nint hwnd, DispatcherQueue queue, Func<int, int, nint> render, Action<bool> setLive, Func<string> renderInfo)
    {
        _hwnd = hwnd;
        _render = render;
        _setLive = setLive;
        _renderInfo = renderInfo;
        _timer = queue.CreateTimer();
        _timer.Interval = TimeSpan.FromMilliseconds(RefreshMs);
        _timer.IsRepeating = true;
        _timer.Tick += (_, _) => OnTick();
        _proc = WndProc;
        _procPtr = Marshal.GetFunctionPointerForDelegate(_proc);
        Win32.SetWindowSubclass(hwnd, _procPtr, SubclassId, 0);
    }

    /// <summary>The window supplies its thumbnail now (the thumbnail clip must be the bitmap's rectangle then: the shell crops the bitmap with it).</summary>
    public bool IsActive => _active;

    /// <summary>Supply the thumbnail (minimised with video) or let DWM draw it; cheap when nothing changes. UI thread.</summary>
    public void SetActive(bool active)
    {
        if (_disposed || active == _active)
        {
            return;
        }
        _active = active;
        int on = active ? 1 : 0;
        Win32.DwmSetWindowAttribute(_hwnd, Win32.DWMWA_FORCE_ICONIC_REPRESENTATION, in on, sizeof(int));
        Win32.DwmSetWindowAttribute(_hwnd, Win32.DWMWA_HAS_ICONIC_BITMAP, in on, sizeof(int));
        if (!active)
        {
            StopLive();
        }
    }

    public void Dispose()
    {
        if (_disposed)
        {
            return;
        }
        SetActive(false);
        _disposed = true;
        Win32.RemoveWindowSubclass(_hwnd, _procPtr, SubclassId);
    }

    private void StopLive()
    {
        _timer.Stop();
        if (_live)
        {
            _live = false;
            _setLive(false);
            Native.LogFileWrite($"taskbar thumbnail: preview off after {_requests} requests");
        }
    }

    private void OnTick()
    {
        if (!_active || Environment.TickCount64 - _lastRequest > IdleMs)
        {
            StopLive();
            return;
        }
        Win32.DwmInvalidateIconicBitmaps(_hwnd);
    }

    private nint WndProc(nint hwnd, uint msg, nuint wParam, nint lParam, nuint id, nuint data)
    {
        try
        {
            if (msg == Win32.WM_DWMSENDICONICTHUMBNAIL && _active)
            {
                _lastRequest = Environment.TickCount64;
                _requests++;
                if (!_live)
                {
                    _live = true;
                    _requests = 1;
                    _setLive(true);
                    Native.LogFileWrite("taskbar thumbnail: shown, preview on");
                }
                if (!_timer.IsRunning)
                {
                    _timer.Start();
                }
                int maxWidth = (int)(((ulong)lParam >> 16) & 0xFFFF);
                int maxHeight = (int)((ulong)lParam & 0xFFFF);
                nint bmp = _render(maxWidth, maxHeight);
                int hr = 0;
                if (bmp != 0)
                {
                    hr = Win32.DwmSetIconicThumbnail(_hwnd, bmp, 0); // DWM keeps a copy
                    Win32.DeleteObject(bmp);
                }
                if ((bmp == 0 || hr < 0) && _requests <= LoggedRequests)
                {
                    Native.LogFileWrite($"taskbar thumbnail: request {_requests}: {_renderInfo()}" +
                                        (bmp != 0 ? $", DwmSetIconicThumbnail 0x{hr:X8}" : ""));
                }
                return 0;
            }
        }
        catch (Exception ex)
        {
            // never let an exception cross the native window procedure
            if (_requests <= LoggedRequests)
            {
                try
                {
                    Native.LogFileWrite($"taskbar thumbnail: request {_requests} failed: {ex.GetType().Name}: {ex.Message}");
                }
                catch (Exception)
                {
                }
            }
        }
        return Win32.DefSubclassProc(hwnd, msg, wParam, lParam);
    }
}
