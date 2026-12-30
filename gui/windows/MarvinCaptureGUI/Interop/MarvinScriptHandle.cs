using Microsoft.Win32.SafeHandles;

namespace PinnacleCapture.Interop;

/// <summary>Wraps a `marvin_script_t*` (a parsed command line); marvin_script_free runs once on dispose.</summary>
public sealed class MarvinScriptHandle : SafeHandleZeroOrMinusOneIsInvalid
{
    public MarvinScriptHandle() : base(true)
    {
    }

    internal MarvinScriptHandle(nint preexistingHandle) : base(true)
    {
        SetHandle(preexistingHandle);
    }

    protected override bool ReleaseHandle()
    {
        Native.marvin_script_free_raw(handle);
        return true;
    }
}
