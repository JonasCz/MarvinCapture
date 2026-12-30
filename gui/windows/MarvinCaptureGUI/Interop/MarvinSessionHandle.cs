using System;
using Microsoft.Win32.SafeHandles;

namespace PinnacleCapture.Interop;

/// <summary>
/// Wraps a `marvin_session_t*`. marvin_open() hands back a raw pointer; this
/// SafeHandle takes ownership of it and guarantees the session is closed exactly
/// once, even on an unhandled exception or finalization. The close is
/// marvin_close_async(): it runs on a core thread, so whichever thread lets the
/// handle go (the UI thread, the preview's render thread) never waits for USB or
/// for files being finalised. The end of the program waits for it with
/// <see cref="Native.CloseWait"/>.
/// </summary>
public sealed class MarvinSessionHandle : SafeHandleZeroOrMinusOneIsInvalid
{
    public MarvinSessionHandle() : base(true)
    {
    }

    internal MarvinSessionHandle(nint preexistingHandle, bool ownsHandle) : base(ownsHandle)
    {
        SetHandle(preexistingHandle);
    }

    protected override bool ReleaseHandle()
    {
        Native.marvin_close_async_raw(handle);
        return true;
    }
}
