using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using Microsoft.UI.Dispatching;
using Microsoft.Win32.SafeHandles;
using PinnacleCapture.Interop;

namespace PinnacleCapture;

/// <summary>
/// Mirrors every engine event and core log line to the console when the app
/// was started from one. A GUI-subsystem exe gets no console of its own, so:
/// if stdout was redirected (<c>MarvinCaptureGUI.exe &gt; log.txt</c>, or a
/// pipe) that is used as is; otherwise the parent's console, if there is
/// one, is attached. Started from Explorer there is neither and this does
/// nothing. The command line option --debug adds the core's debug lines
/// (MainWindow.ParseCommandLine sets the log level).
///
/// Whether or not there is a console, the same goes into a log file in %TEMP%
/// (<see cref="StartLogFile"/>, marvin_log_file_start): the core writes its own log
/// lines there from the thread that logs them, so the file is complete even while
/// the UI thread hangs; this class adds the lines that are not core log lines
/// (events, exceptions).
/// </summary>
internal static partial class ConsoleOutput
{
    private static TextWriter? _out;

    /// <summary>A console (or redirected stdout) is attached.</summary>
    public static bool Enabled => _out is not null;
    private static readonly object _lock = new();

    /// <summary>The log file in %TEMP% (Windows' temporary-file clean-up removes old ones; the core deletes ours after 7 days), or null.</summary>
    public static string? LogFilePath { get; private set; }

    public static void StartLogFile()
    {
        try
        {
            LogFilePath = Native.LogFileStart();
            if (LogFilePath is not null)
            {
                var v = typeof(ConsoleOutput).Assembly.GetName().Version;
                Native.LogFileWrite($"MarvinCaptureGUI {v}, {Environment.OSVersion}, process {Environment.ProcessId}");
                Write($"log file: {LogFilePath}");
            }
        }
        catch
        {
            LogFilePath = null; // marvin-core.dll missing: the crash log says so
        }
    }

    public static void Init()
    {
        try
        {
            var h = GetStdHandle(StdOutputHandle);
            if (h != 0 && h != -1 && GetFileType(h) != FileTypeUnknown)
            {
                _out = Open(new SafeFileHandle(h, ownsHandle: false));
            }
            else if (AttachConsole(AttachParentProcess))
            {
                var con = CreateFileW("CONOUT$", GenericWrite, FileShareWrite, 0, OpenExisting, 0, 0);
                if (con != -1)
                {
                    _out = Open(new SafeFileHandle(con, ownsHandle: true));
                    _out.WriteLine(); // start below the shell prompt it returned to
                }
            }
        }
        catch
        {
            _out = null;
        }
    }

    private static ConsoleCtrlHandler? _ctrlProc;   // kept alive: native code holds the pointer
    private static DispatcherQueue? _ctrlQueue;
    private static Action? _ctrlRelease;
    private static int _ctrlInterrupts;

    /// <summary>
    /// When the GUI was started from a console, Ctrl+C, closing the console, logoff and shutdown end the
    /// process without running any managed code, and the capture file stays unfinalised. This runs
    /// <paramref name="release"/> (stop, finalise, marvin_close) on the UI thread and holds the handler
    /// until it is done, as the CLI does; Windows still ends the process after its own time limit for
    /// the close, logoff and shutdown events. A second Ctrl+C quits at once.
    /// </summary>
    public static void RegisterCtrlHandler(DispatcherQueue queue, Action release)
    {
        _ctrlQueue = queue;
        _ctrlRelease = release;
        _ctrlProc ??= OnCtrl;
        SetConsoleCtrlHandler(Marshal.GetFunctionPointerForDelegate(_ctrlProc), true);   // fails harmlessly without an attached console
    }

    private static bool OnCtrl(uint type)
    {
        const uint CtrlC = 0, CtrlBreak = 1, CtrlClose = 2, CtrlLogoff = 5, CtrlShutdown = 6;
        if (type != CtrlC && type != CtrlBreak && type != CtrlClose && type != CtrlLogoff && type != CtrlShutdown)
        {
            return false;
        }
        bool interrupt = type == CtrlC || type == CtrlBreak;
        if (interrupt && Interlocked.Increment(ref _ctrlInterrupts) >= 2)
        {
            Environment.Exit(130);
        }
        var done = new ManualResetEventSlim();
        var release = _ctrlRelease;
        bool queued = _ctrlQueue?.TryEnqueue(() =>
        {
            try { release?.Invoke(); }
            finally { done.Set(); }
        }) ?? false;
        if (queued)
        {
            done.Wait();
        }
        if (interrupt)
        {
            Environment.Exit(130);
        }
        return true;
    }

    [UnmanagedFunctionPointer(CallingConvention.Winapi)]
    private delegate bool ConsoleCtrlHandler(uint ctrlType);

    [LibraryImport("kernel32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool SetConsoleCtrlHandler(nint handler, [MarshalAs(UnmanagedType.Bool)] bool add);

    private static TextWriter Open(SafeFileHandle h) =>
        new StreamWriter(new FileStream(h, FileAccess.Write), new UTF8Encoding(false)) { AutoFlush = true };

    public static void WriteEvent(in MarvinEvent evt)
    {
        if (evt.Kind == MarvinEventKind.Log)
        {
            // the core has written it to the log file itself
            if (_out is not null)
            {
                WriteConsole($"{LevelName(evt.A)}: {evt.Text.Trim()}");
            }
            return;
        }
        if (Native.FormatEvent(in evt) is { } line)
        {
            Write(line);
        }
    }

    /// <summary>A line for the console (if any) and the log file.</summary>
    public static void Write(string line)
    {
        if (LogFilePath is not null)
        {
            try
            {
                Native.LogFileWrite(line);
            }
            catch
            {
                // best effort
            }
        }
        WriteConsole(line);
    }

    private static void WriteConsole(string line)
    {
        if (_out is null)
        {
            return;
        }
        lock (_lock)
        {
            try
            {
                _out.WriteLine($"[{DateTime.Now:HH:mm:ss.fff}] {line}");
            }
            catch
            {
                _out = null; // console or pipe went away
            }
        }
    }

    private static string LevelName(int level) => level switch
    {
        0 => "debug",
        1 => "info",
        2 => "warning",
        _ => "error",
    };

    private const int StdOutputHandle = -11;
    private const int AttachParentProcess = -1;
    private const uint FileTypeUnknown = 0;
    private const uint GenericWrite = 0x40000000;
    private const uint FileShareWrite = 0x2;
    private const uint OpenExisting = 3;

    [LibraryImport("kernel32.dll")]
    private static partial nint GetStdHandle(int nStdHandle);

    [LibraryImport("kernel32.dll")]
    private static partial uint GetFileType(nint hFile);

    [LibraryImport("kernel32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool AttachConsole(int dwProcessId);

    [LibraryImport("kernel32.dll", StringMarshalling = StringMarshalling.Utf16)]
    private static partial nint CreateFileW(string name, uint access, uint share, nint security,
                                            uint creation, uint flags, nint template);
}
