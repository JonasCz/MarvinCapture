using System;
using System.Diagnostics.CodeAnalysis;
using System.Runtime.InteropServices;
using System.Threading;
using Microsoft.UI.Xaml.Controls;
using PinnacleCapture.Interop;
using Vortice.Direct3D;
using Vortice.Direct3D11;
using Vortice.DXGI;
using Vortice.D3DCompiler;
using Vortice.Mathematics;

namespace PinnacleCapture.Preview;

/// <summary>
/// Owns the Direct3D11 swap chain bound to the right-pane SwapChainPanel and
/// a dedicated render thread that blocks in marvin_preview_wait() and only
/// presents on a genuinely new frame -- there is no timer, no polling loop,
/// so idle CPU stays near zero exactly as the spec asks for.
///
/// Pacing: every frame carries the time the core's jitter buffer wants it
/// shown at (MarvinFrame.PresentTime). The render thread sleeps until the first
/// compositor refresh at or after that time and presents then, so the hold
/// time of each frame is decided by the refresh grid, not by when the frame
/// happened to be decoded. The refresh grid comes from DWM's timing info,
/// which follows the rate DWM actually composes at (on Windows 10 with mixed
/// refresh rate monitors that is the primary monitor's, see docs).
///
/// Threading contract: every D3D call (device context use, ResizeBuffers,
/// Present) happens either on the render thread or under `_gate`. The UI
/// thread only ever touches `_gate`-guarded state through
/// OnPanelSizeChanged/OnCompositionScaleChanged/SetPaused, never the D3D
/// context directly, so a resize can never race a frame upload.
/// </summary>
public sealed class D3DPreview : IDisposable
{
    [ComImport]
    [Guid("63AAD0B8-7C24-40FF-85A8-640D944CC325")]
    [InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    private interface ISwapChainPanelNative
    {
        void SetSwapChain(nint swapChain);
    }

    private readonly SwapChainPanel _panel;
    private readonly Func<MarvinSessionHandle?> _sessionProvider;
    private readonly object _gate = new();

    private ID3D11Device? _device;
    private ID3D11DeviceContext? _context;
    private IDXGISwapChain1? _swapChain;
    private ID3D11RenderTargetView? _rtv;
    private ID3D11VertexShader? _vs;
    private ID3D11PixelShader? _ps;
    private ID3D11SamplerState? _sampler;
    private ID3D11Buffer? _matrixBuffer;

    private ID3D11Texture2D? _texY, _texU, _texV;
    private ID3D11ShaderResourceView? _srvY, _srvU, _srvV;
    private int _planeWidth, _planeHeight, _chromaShiftX, _chromaShiftY;
    private MarvinFrame _lastFrame; // geometry only; plane pointers are stale after unlock and never used by Draw
    private bool _hasLastFrame;

    private int _pixelWidth = 1, _pixelHeight = 1;
    private double _compositionScaleX = 1, _compositionScaleY = 1;
    private double _appliedScaleX, _appliedScaleY;

    private Thread? _renderThread;
    private nint _timer; // high-resolution waitable timer for the pacing sleeps, 0 = fall back to Thread.Sleep
    private volatile bool _running;
    private volatile bool _paused;
    private volatile bool _thumbLive; // paused, but the taskbar thumbnail wants fresh frames
    private readonly ManualResetEventSlim _wake = new(false);

    /// <summary>Tell the render thread a session was opened (or anything else worth re-checking).</summary>
    public void Wake() => _wake.Set();
    private ulong _lastSeq;

    public bool HasSignal { get; private set; }

    /// <summary>Drawing fails (usually a lost graphics device, which is not recreated), until a frame is drawn again.</summary>
    public bool Failed => _failed;
    private volatile bool _failed;
    private long _failLoggedTick; // under _gate; 0 = never

    /// <summary>Remember that drawing failed and log why: when it starts, then at most once a minute.</summary>
    private void ReportFailure(string what, Exception ex)
    {
        lock (_gate)
        {
            _failed = true;
            long now = Environment.TickCount64;
            if (_failLoggedTick != 0 && now - _failLoggedTick < 60_000)
            {
                return;
            }
            _failLoggedTick = now;
            string device;
            try
            {
                int reason = _device?.DeviceRemovedReason.Code ?? 0;
                device = reason == 0 ? "graphics device still there" : $"graphics device lost, reason 0x{reason:X8}";
            }
            catch (Exception e)
            {
                device = $"graphics device state unknown ({e.Message})";
            }
            ConsoleOutput.Write($"warning: preview: {what} failed: {ex.GetType().Name} 0x{ex.HResult:X8} {ex.Message.Trim()}; {device}");
        }
    }

    /// <summary>Display aspect of the last presented frame (override applied), 0 if none yet.</summary>
    public int FrameDarNum => Volatile.Read(ref _frameDarNum);
    public int FrameDarDen => Volatile.Read(ref _frameDarDen);
    private int _frameDarNum, _frameDarDen;

    /// <summary>Environment.TickCount64 of the last presented frame (0 = never).</summary>
    public long LastFrameTick => Interlocked.Read(ref _lastFrameTick);
    private long _lastFrameTick;

    /// <summary>Forget the last frame (e.g. after the session closed) so the overlay comes back.</summary>
    public void ResetFrameState()
    {
        Interlocked.Exchange(ref _lastFrameTick, 0);
        _lastSeq = 0;
        _hasLastFrame = false;
    }

    public D3DPreview(SwapChainPanel panel, Func<MarvinSessionHandle?> sessionProvider)
    {
        _panel = panel;
        _sessionProvider = sessionProvider;
    }

    public void Initialize()
    {
        CreateDeviceAndSwapChain();
        CreateShaders();

        _panel.SizeChanged += (_, __) => OnPanelSizeChanged();
        _panel.CompositionScaleChanged += (_, __) => OnPanelSizeChanged();

        OnPanelSizeChanged();

        _timer = Win32.CreateWaitableTimerExW(0, 0, Win32.CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, Win32.TIMER_ALL_ACCESS);

        _running = true;
        _renderThread = new Thread(RenderLoop) { IsBackground = true, Name = "PinnaclePreviewRender" };
        _renderThread.Start();
    }

    private void CreateDeviceAndSwapChain()
    {
        FeatureLevel[] levels = { FeatureLevel.Level_11_1, FeatureLevel.Level_11_0, FeatureLevel.Level_10_1, FeatureLevel.Level_10_0 };
        DeviceCreationFlags flags = DeviceCreationFlags.BgraSupport;
#if DEBUG
        // Only enabled if the D3D debug layer happens to be installed; harmless otherwise since
        // D3D11CreateDevice below falls back automatically when Debug creation fails.
#endif
        ID3D11Device device;
        ID3D11DeviceContext context;
        var result = D3D11.D3D11CreateDevice(null, DriverType.Hardware, flags, levels, out device, out context);
        if (result.Failure)
        {
            // No usable GPU (e.g. a VM / RDP session): fall back to WARP so the preview still works.
            result = D3D11.D3D11CreateDevice(null, DriverType.Warp, flags, levels, out device, out context);
            result.CheckError();
        }
        _device = device;
        _context = context;

        using var dxgiDevice = _device!.QueryInterface<IDXGIDevice>();
        using var adapter = dxgiDevice.GetAdapter();
        using var factory = adapter.GetParent<IDXGIFactory2>();

        var desc = new SwapChainDescription1
        {
            Width = 1,
            Height = 1,
            Format = Format.B8G8R8A8_UNorm,
            Stereo = false,
            SampleDescription = new SampleDescription(1, 0),
            BufferUsage = Usage.RenderTargetOutput,
            BufferCount = 2,
            Scaling = Vortice.DXGI.Scaling.Stretch,
            SwapEffect = SwapEffect.FlipSequential,
            AlphaMode = Vortice.DXGI.AlphaMode.Premultiplied,
        };

        _swapChain = factory.CreateSwapChainForComposition(_device, desc);

        var panelNative = WinRT.CastExtensions.As<ISwapChainPanelNative>(_panel);
        panelNative.SetSwapChain(_swapChain.NativePointer);

        CreateRenderTargetView();
    }

    [MemberNotNull(nameof(_rtv))]
    private void CreateRenderTargetView()
    {
        _rtv?.Dispose();
        using var backBuffer = _swapChain!.GetBuffer<ID3D11Texture2D>(0);
        _rtv = _device!.CreateRenderTargetView(backBuffer);
    }

    private void CreateShaders()
    {
        ReadOnlyMemory<byte> vsBlob = Compiler.Compile(Shaders.VertexShaderSource, "VSMain", "preview_vs", "vs_4_0");
        ReadOnlyMemory<byte> psBlob = Compiler.Compile(Shaders.PixelShaderSource, "PSMain", "preview_ps", "ps_4_0");
        _vs = _device!.CreateVertexShader(vsBlob.Span);
        _ps = _device!.CreatePixelShader(psBlob.Span);

        // Bilinear, clamped: handles DAR scaling and the chroma upsample for 4:2:2 / 4:1:1 / 4:2:0.
        _sampler = _device.CreateSamplerState(SamplerDescription.LinearClamp);

        _matrixBuffer = _device.CreateBuffer(new BufferDescription
        {
            ByteWidth = 12 * sizeof(float), // 3 rows of float4 (row-major 3x4, padded to vec4 per HLSL cbuffer rules)
            Usage = ResourceUsage.Dynamic,
            BindFlags = BindFlags.ConstantBuffer,
            CPUAccessFlags = CpuAccessFlags.Write,
        });
    }

    // ---- resize / visibility -------------------------------------------------------------

    private void OnPanelSizeChanged()
    {
        try
        {
            ResizeToPanel();
        }
        catch (Exception ex) when (ex is not OutOfMemoryException)
        {
            _appliedScaleX = 0; // not applied: the next size event tries again
            ReportFailure("resizing", ex);
        }
    }

    private void ResizeToPanel()
    {
        lock (_gate)
        {
            _compositionScaleX = _panel.CompositionScaleX <= 0 ? 1 : _panel.CompositionScaleX;
            _compositionScaleY = _panel.CompositionScaleY <= 0 ? 1 : _panel.CompositionScaleY;
            int w = Math.Max(1, (int)(_panel.ActualWidth * _compositionScaleX));
            int h = Math.Max(1, (int)(_panel.ActualHeight * _compositionScaleY));
            if (w == _pixelWidth && h == _pixelHeight && _appliedScaleX == _compositionScaleX && _appliedScaleY == _compositionScaleY)
            {
                return;
            }
            _appliedScaleX = _compositionScaleX;
            _appliedScaleY = _compositionScaleY;
            _pixelWidth = w;
            _pixelHeight = h;

            _rtv?.Dispose();
            _rtv = null;
            _swapChain!.ResizeBuffers(2, (uint)w, (uint)h, Format.B8G8R8A8_UNorm, SwapChainFlags.None).CheckError();
            CreateRenderTargetView();

            // The buffers are in physical pixels, but a SwapChainPanel maps one
            // swap-chain pixel to one DIP. Scale back down by the composition
            // scale, or at 150 % DPI the picture is shown 1.5x too big and cropped.
            using var sc2 = _swapChain.QueryInterfaceOrNull<IDXGISwapChain2>();
            if (sc2 is not null)
            {
                sc2.MatrixTransform = System.Numerics.Matrix3x2.CreateScale(
                    (float)(1.0 / _compositionScaleX), (float)(1.0 / _compositionScaleY));
            }

            // Re-present the last frame at the new size so a paused / still
            // source doesn't leave a stretched or blank surface after a resize.
            if (_hasLastFrame && !_paused)
            {
                Draw(in _lastFrame);
            }
        }
    }

    public void SetPaused(bool paused)
    {
        if (_paused == paused)
        {
            return;
        }
        _paused = paused;
        _wake.Set();
        ApplyPreviewEnable();
    }

    /// <summary>
    /// While paused (minimised), keep taking frames for the taskbar thumbnail: the core decodes
    /// again and the render thread uploads the newest frame a few times a second, but nothing is
    /// presented. Only on while the shell is asking for thumbnails (see IconicThumbnail).
    /// </summary>
    public void SetThumbnailLive(bool live)
    {
        if (_thumbLive == live)
        {
            return;
        }
        _thumbLive = live;
        _wake.Set();
        ApplyPreviewEnable();
    }

    private void ApplyPreviewEnable()
    {
        var s = _sessionProvider();
        if (s is not null && !s.IsInvalid)
        {
            Native.PreviewEnable(s, !_paused || _thumbLive);
        }
    }

    /// <summary>What the last RenderThumbnail produced or why it produced nothing, for the log.</summary>
    public string LastThumbnailInfo { get; private set; } = "";

    /// <summary>A frame is in the textures (RenderThumbnail has something to draw).</summary>
    public bool HasFrame
    {
        get
        {
            lock (_gate)
            {
                return _hasLastFrame;
            }
        }
    }

    /// <summary>
    /// The last frame, display aspect applied, as a top-down 32-bit DIB section that fits in
    /// maxWidth x maxHeight (what DwmSetIconicThumbnail takes); the caller deletes it. 0 when
    /// there is no frame. The bitmap (width x height) is always 4:3 and filled: a 16:9 picture is
    /// cropped at the sides, like the thumbnail of the window on screen (MainWindow.UpdateThumbnailClip).
    /// UI thread; D3D use is under _gate like every other caller's.
    /// </summary>
    public unsafe nint RenderThumbnail(int maxWidth, int maxHeight, out int width, out int height)
    {
        width = height = 0;
        if (maxWidth < 1 || maxHeight < 1)
        {
            LastThumbnailInfo = $"no bitmap: max size {maxWidth}x{maxHeight}";
            return 0;
        }
        lock (_gate)
        {
            if (!_hasLastFrame || _device is null || _context is null || _texY is null)
            {
                LastThumbnailInfo = $"no bitmap: hasFrame={_hasLastFrame} device={_device is not null} textures={_texY is not null}";
                return 0;
            }
            Native.FitRect(4, 3, maxWidth, maxHeight, out _, out _, out int w, out int h);
            w = Math.Clamp(w, 1, maxWidth);
            h = Math.Clamp(h, 1, maxHeight);
            width = w;
            height = h;
            // The picture covers the bitmap, centred; what sticks out is cut off by the render target.
            double dar = _lastFrame.DarNum > 0 && _lastFrame.DarDen > 0
                ? (double)_lastFrame.DarNum / _lastFrame.DarDen : 4.0 / 3;
            float pw = (float)Math.Max(w, h * dar), ph = (float)Math.Max(h, w / dar);

            var desc = new Texture2DDescription
            {
                Width = (uint)w,
                Height = (uint)h,
                MipLevels = 1,
                ArraySize = 1,
                Format = Format.B8G8R8A8_UNorm,
                SampleDescription = new SampleDescription(1, 0),
                Usage = ResourceUsage.Default,
                BindFlags = BindFlags.RenderTarget,
            };
            using var target = _device.CreateTexture2D(desc);
            using var rtv = _device.CreateRenderTargetView(target);
            desc.Usage = ResourceUsage.Staging;
            desc.BindFlags = BindFlags.None;
            desc.CPUAccessFlags = CpuAccessFlags.Read;
            using var staging = _device.CreateTexture2D(desc);

            _context.OMSetRenderTargets(rtv);
            _context.ClearRenderTargetView(rtv, new Color4(0, 0, 0, 1));
            _context.RSSetViewport(new Viewport((w - pw) / 2, (h - ph) / 2, pw, ph));
            DrawQuad();
            _context.CopyResource(staging, target);

            var info = new Win32.BITMAPINFOHEADER
            {
                Size = (uint)sizeof(Win32.BITMAPINFOHEADER),
                Width = w,
                Height = -h, // top-down
                Planes = 1,
                BitCount = 32,
            };
            var mapped = _context.Map(staging, 0, MapMode.Read);
            try
            {
                nint bmp = Win32.CreateDIBSection(0, in info, 0, out nint bits, 0, 0);
                if (bmp == 0 || bits == 0)
                {
                    LastThumbnailInfo = $"no bitmap: CreateDIBSection {w}x{h} failed (bmp={bmp != 0} bits={bits != 0})";
                    if (bmp != 0)
                    {
                        Win32.DeleteObject(bmp);
                    }
                    return 0;
                }
                // The shader writes alpha 1, so the pixels are already premultiplied as DWM wants.
                for (int row = 0; row < h; row++)
                {
                    Buffer.MemoryCopy((byte*)mapped.DataPointer + (long)row * mapped.RowPitch,
                        (byte*)bits + (long)row * w * 4, (long)w * 4, (long)w * 4);
                }
                uint centre = ((uint*)bits)[(long)(h / 2) * w + w / 2];
                uint corner = ((uint*)bits)[0];
                LastThumbnailInfo = $"frame {_lastFrame.Width}x{_lastFrame.Height} dar {_lastFrame.DarNum}:{_lastFrame.DarDen} " +
                                    $"-> bitmap {w}x{h} (max {maxWidth}x{maxHeight}), row pitch {mapped.RowPitch}, " +
                                    $"pixel centre 0x{centre:X8} corner 0x{corner:X8} (AARRGGBB)";
                return bmp;
            }
            finally
            {
                _context.Unmap(staging, 0);
            }
        }
    }

    // ---- render thread --------------------------------------------------------------------

    private void RenderLoop()
    {
        while (_running)
        {
            if (_paused && !_thumbLive)
            {
                // Parked, not polling: SetPaused(false) / SetThumbnailLive(true) / Wake() signals us.
                _wake.Wait(1000);
                _wake.Reset();
                continue;
            }

            var session = _sessionProvider();
            if (session is null || session.IsInvalid)
            {
                HasSignal = false;
                _wake.Wait(1000); // Wake() is called when a session opens
                _wake.Reset();
                continue;
            }

            // Hold a reference on the session for the whole wait/lock/upload/unlock
            // sequence: if the UI disposes the handle meanwhile, marvin_close is deferred
            // until we let go, so a locked frame is never outlived by its session.
            bool added = false;
            try
            {
                session.DangerousAddRef(ref added);
            }
            catch (ObjectDisposedException)
            {
                continue;
            }
            try
            {
                RenderOne(session);
            }
            catch (Exception ex) when (ex is not OutOfMemoryException)
            {
                // A lost device or a driver hiccup must not kill the render thread.
                ReportFailure("drawing", ex);
                Thread.Sleep(100);
            }
            finally
            {
                if (added)
                {
                    session.DangerousRelease();
                }
            }
        }
    }

    private void RenderOne(MarvinSessionHandle session)
    {
        int waited = Native.PreviewWait(session, _lastSeq, 100);
        if (waited <= 0)
        {
            // Timeout (0) or session closing (-1).
            if (waited < 0)
            {
                HasSignal = false;
                Thread.Sleep(50);
            }
            return;
        }

        if (_paused)
        {
            if (_thumbLive)
            {
                TakeThumbnailFrame(session);
            }
            return;
        }
        if (!Native.PreviewNextTime(session, out double due))
        {
            Thread.Sleep(5); // a newer frame exists but none is queued (cannot normally happen): don't spin
            return;
        }
        double refresh = WaitForRefresh(due);
        if (_paused || Native.PreviewLockDue(session, refresh, out var frame) != MarvinStatus.Ok)
        {
            return;
        }
        try
        {
            _lastSeq = frame.Seq;
            lock (_gate)
            {
                UploadFrame(in frame);
            }
        }
        finally
        {
            // Unlock as soon as the planes are copied; drawing needs only our textures.
            Native.PreviewUnlock(session);
        }

        lock (_gate)
        {
            _lastFrame = frame;
            _hasLastFrame = true;
            Volatile.Write(ref _frameDarNum, frame.DarNum);
            Volatile.Write(ref _frameDarDen, frame.DarDen);
            Draw(in frame);
        }
        if (_failed)
        {
            _failed = false;
            ConsoleOutput.Write("preview: drawing works again");
        }
        HasSignal = true;
        Interlocked.Exchange(ref _lastFrameTick, Environment.TickCount64);
    }

    /// <summary>
    /// Minimised with the taskbar thumbnail showing: upload the newest frame for RenderThumbnail,
    /// no pacing and no present. The shell asks about five times a second, so one upload per
    /// ~150 ms is plenty.
    /// </summary>
    private void TakeThumbnailFrame(MarvinSessionHandle session)
    {
        if (Native.PreviewLock(session, out var frame) != MarvinStatus.Ok)
        {
            return;
        }
        try
        {
            _lastSeq = frame.Seq;
            lock (_gate)
            {
                UploadFrame(in frame);
            }
        }
        finally
        {
            Native.PreviewUnlock(session);
        }
        lock (_gate)
        {
            _lastFrame = frame;
            _hasLastFrame = true;
            Volatile.Write(ref _frameDarNum, frame.DarNum);
            Volatile.Write(ref _frameDarDen, frame.DarDen);
        }
        HasSignal = true;
        Interlocked.Exchange(ref _lastFrameTick, Environment.TickCount64);
        for (int i = 0; i < 3 && _running && _paused && _thumbLive; i++)
        {
            SleepSeconds(0.05);
        }
    }

    // ---- pacing ---------------------------------------------------------------------------

    /// <summary>
    /// Sleeps until the first compositor refresh at or after <paramref name="due"/>
    /// (marvin_clock_now() seconds) and returns that refresh's time; presenting right
    /// after it puts the frame on screen a fixed number of refreshes later, the same
    /// for every frame. Without DWM timing (no compositor), just waits for due.
    /// </summary>
    private double WaitForRefresh(double due)
    {
        // Bounded (200 refreshes at most), whatever the clocks say.
        for (int i = 0; i < 200 && _running && !_paused; i++)
        {
            double now = Native.ClockNow();
            if (!LastRefresh(now, out double refresh, out double period))
            {
                if (due <= now)
                {
                    return now;
                }
                SleepSeconds(Math.Min(due - now, 0.1));
                continue;
            }
            if (due <= refresh)
            {
                return refresh;
            }
            if (due - refresh > 0.5)
            {
                return due; // clocks disagree: show it now rather than stall
            }
            SleepSeconds(refresh + period - now + 0.0005); // just past the next refresh
        }
        return Native.ClockNow();
    }

    /// <summary>The latest compositor refresh at or before now, on the marvin_clock_now() clock.</summary>
    private static bool LastRefresh(double now, out double refresh, out double period)
    {
        refresh = period = 0;
        var info = new Win32.DWM_TIMING_INFO { CbSize = (uint)Marshal.SizeOf<Win32.DWM_TIMING_INFO>() };
        if (Win32.DwmGetCompositionTimingInfo(0, ref info) < 0 || info.QpcRefreshPeriod == 0 || info.QpcVBlank == 0)
        {
            return false;
        }
        // DWM times are QueryPerformanceCounter ticks (Stopwatch's clock); move them onto the core's clock.
        double freq = System.Diagnostics.Stopwatch.Frequency;
        double offset = now - System.Diagnostics.Stopwatch.GetTimestamp() / freq;
        period = info.QpcRefreshPeriod / freq;
        if (period < 0.002 || period > 0.1)
        {
            return false;
        }
        // QpcVBlank can be a past or the next refresh, and goes stale while nothing on screen
        // changes; the refresh period is exact, so extrapolate the grid to now.
        double vblank = info.QpcVBlank / freq + offset;
        refresh = vblank + Math.Floor((now - vblank) / period) * period;
        return true;
    }

    private void SleepSeconds(double seconds)
    {
        if (seconds <= 0)
        {
            return;
        }
        if (_timer != 0)
        {
            long dueTime = -(long)(seconds * 10_000_000); // relative, 100 ns units
            if (Win32.SetWaitableTimer(_timer, dueTime, 0, 0, 0, false))
            {
                Win32.WaitForSingleObject(_timer, 1000);
                return;
            }
        }
        Thread.Sleep(Math.Max(1, (int)(seconds * 1000)));
    }

    private unsafe void UploadFrame(in MarvinFrame frame)
    {
        EnsureTextures(frame.Width, frame.Height, frame.ChromaShiftX, frame.ChromaShiftY);

        UploadPlane(_texY!, frame.Plane0, frame.Stride0, frame.Width, frame.Height);
        int cw = Math.Max(1, frame.Width >> frame.ChromaShiftX);
        int ch = Math.Max(1, frame.Height >> frame.ChromaShiftY);
        UploadPlane(_texU!, frame.Plane1, frame.Stride1, cw, ch);
        UploadPlane(_texV!, frame.Plane2, frame.Stride2, cw, ch);

        // Constant buffer: 3x4 row-major matrix from the core, packed as
        // three float4 rows (HLSL cbuffer packing already aligns float4 to
        // 16 bytes, matching marvin_yuv_to_rgb_matrix's 12-float layout).
        float[] m = Native.YuvToRgbMatrix(frame.Matrix, frame.FullRange != 0);
        var mapped = _context!.Map(_matrixBuffer!, 0, MapMode.WriteDiscard);
        new Span<float>(mapped.DataPointer.ToPointer(), 12).Clear();
        var dst = new Span<float>(mapped.DataPointer.ToPointer(), 12);
        m.AsSpan(0, 12).CopyTo(dst);
        _context.Unmap(_matrixBuffer!, 0);
    }

    private unsafe void UploadPlane(ID3D11Texture2D tex, nint srcPlane, int srcStride, int width, int height)
    {
        if (srcPlane == 0)
        {
            return;
        }
        var mapped = _context!.Map(tex, 0, MapMode.WriteDiscard);
        byte* src = (byte*)srcPlane;
        byte* dst = (byte*)mapped.DataPointer;
        int copyBytes = Math.Min(width, srcStride);
        for (int row = 0; row < height; row++)
        {
            Buffer.MemoryCopy(src + (long)row * srcStride, dst + (long)row * mapped.RowPitch, mapped.RowPitch, copyBytes);
        }
        _context.Unmap(tex, 0);
    }

    private void EnsureTextures(int width, int height, int shiftX, int shiftY)
    {
        if (_texY is not null && _planeWidth == width && _planeHeight == height &&
            _chromaShiftX == shiftX && _chromaShiftY == shiftY)
        {
            return;
        }

        _srvY?.Dispose(); _srvU?.Dispose(); _srvV?.Dispose();
        _texY?.Dispose(); _texU?.Dispose(); _texV?.Dispose();

        _planeWidth = width; _planeHeight = height; _chromaShiftX = shiftX; _chromaShiftY = shiftY;
        int cw = Math.Max(1, width >> shiftX);
        int ch = Math.Max(1, height >> shiftY);

        _texY = CreatePlaneTexture(width, height);
        _texU = CreatePlaneTexture(cw, ch);
        _texV = CreatePlaneTexture(cw, ch);
        _srvY = _device!.CreateShaderResourceView(_texY);
        _srvU = _device.CreateShaderResourceView(_texU);
        _srvV = _device.CreateShaderResourceView(_texV);
    }

    private ID3D11Texture2D CreatePlaneTexture(int width, int height) => _device!.CreateTexture2D(new Texture2DDescription
    {
        Width = (uint)Math.Max(1, width),
        Height = (uint)Math.Max(1, height),
        MipLevels = 1,
        ArraySize = 1,
        Format = Format.R8_UNorm,
        SampleDescription = new SampleDescription(1, 0),
        Usage = ResourceUsage.Dynamic,
        BindFlags = BindFlags.ShaderResource,
        CPUAccessFlags = CpuAccessFlags.Write,
    });

    private void Draw(in MarvinFrame frame)
    {
        if (_context is null)
        {
            return;
        }
        if (_rtv is null)
        {
            CreateRenderTargetView(); // a failed resize left none
        }

        _context.OMSetRenderTargets(_rtv);
        _context.ClearRenderTargetView(_rtv, new Color4(0, 0, 0, 1));

        Native.FitRect(frame.DarNum, frame.DarDen, _pixelWidth, _pixelHeight, out int x, out int y, out int rw, out int rh);
        _context.RSSetViewport(new Viewport(x, y, Math.Max(1, rw), Math.Max(1, rh)));
        DrawQuad();

        _swapChain!.Present(1, PresentFlags.None).CheckError(); // returns the error, does not throw by itself
    }

    /// <summary>Draws the uploaded frame into the bound render target's viewport (under _gate).</summary>
    private void DrawQuad()
    {
        var context = _context!;
        context.IASetPrimitiveTopology(PrimitiveTopology.TriangleList);
        context.VSSetShader(_vs);
        context.PSSetShader(_ps);
        context.PSSetShaderResources(0, new[] { _srvY!, _srvU!, _srvV! });
        context.PSSetSampler(0, _sampler);
        context.VSSetConstantBuffer(0, _matrixBuffer);
        context.PSSetConstantBuffer(0, _matrixBuffer);
        context.Draw(3, 0);
    }

    public void Dispose()
    {
        _running = false;
        _wake.Set();
        // Every wait in the render loop is bounded and checks _running, so this returns within a
        // fraction of a second. It must not time out: the loop's reference on the session handle is
        // what delays marvin_close, and a late marvin_close would keep the device locked after Dispose.
        _renderThread?.Join();
        if (_timer != 0)
        {
            Win32.CloseHandle(_timer);
            _timer = 0;
        }

        _srvY?.Dispose(); _srvU?.Dispose(); _srvV?.Dispose();
        _texY?.Dispose(); _texU?.Dispose(); _texV?.Dispose();
        _matrixBuffer?.Dispose();
        _sampler?.Dispose();
        _vs?.Dispose();
        _ps?.Dispose();
        _rtv?.Dispose();
        _swapChain?.Dispose();
        _context?.Dispose();
        _device?.Dispose();
    }
}
