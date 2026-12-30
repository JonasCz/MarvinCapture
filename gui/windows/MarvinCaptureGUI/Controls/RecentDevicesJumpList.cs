using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;

namespace PinnacleCapture.Controls;

/// <summary>
/// The "Recent devices" section of the taskbar button's jump list. Each entry starts this program
/// with --device; MainWindow brings the window that has the device forward instead when there is
/// one. The entries and their texts are the core's (marvin_device_recent). The app is unpackaged, so
/// this is the shell's ICustomDestinationList, not the WinRT JumpList. Strings and structs are
/// passed as pointers (the project disables runtime marshalling).
/// </summary>
internal static unsafe class RecentDevicesJumpList
{
    [ComImport, Guid("77F10CF0-3DB5-4966-B520-B7C54FD35ED6")]
    private class DestinationListClass
    {
    }

    [ComImport, Guid("2D3468C1-36A7-43B6-AC24-D3F02FD9607A")]
    private class ObjectCollectionClass
    {
    }

    [ComImport, Guid("00021401-0000-0000-C000-000000000046")]
    private class ShellLinkClass
    {
    }

    // The vtable order matters: every member up to the last one called is declared.

    [ComImport, Guid("6332DEBF-87B5-4670-90C0-5E57B408A49E"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    private interface ICustomDestinationList
    {
        void SetAppID(nint appId);
        void BeginList(uint* minSlots, Guid* riid, nint* removed);
        void AppendCategory(nint category, nint items);
        void AppendKnownCategory(int category);
        void AddUserTasks(nint tasks);
        void CommitList();
    }

    [ComImport, Guid("5632B1A4-E38A-400A-928A-D4CD63230295"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    private interface IObjectCollection
    {
        // IObjectArray
        void GetCount(uint* count);
        void GetAt(uint index, Guid* riid, nint* item);
        // IObjectCollection
        void AddObject(nint item);
    }

    [ComImport, Guid("000214F9-0000-0000-C000-000000000046"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    private interface IShellLinkW
    {
        void GetPath(nint file, int cch, nint findData, uint flags);
        void GetIDList(nint* idList);
        void SetIDList(nint idList);
        void GetDescription(nint name, int cch);
        void SetDescription(nint name);
        void GetWorkingDirectory(nint dir, int cch);
        void SetWorkingDirectory(nint dir);
        void GetArguments(nint args, int cch);
        void SetArguments(nint args);
        void GetHotkey(ushort* hotkey);
        void SetHotkey(ushort hotkey);
        void GetShowCmd(int* show);
        void SetShowCmd(int show);
        void GetIconLocation(nint path, int cch, int* icon);
        void SetIconLocation(nint path, int icon);
        void SetRelativePath(nint path, uint reserved);
        void Resolve(nint hwnd, uint flags);
        void SetPath(nint file);
    }

    [ComImport, Guid("886D8EEB-8CF2-4446-8D02-CDBA1DBDCF99"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    private interface IPropertyStore
    {
        void GetCount(uint* count);
        void GetAt(uint index, PropertyKey* key);
        void GetValue(PropertyKey* key, PropVariant* value);
        void SetValue(PropertyKey* key, PropVariant* value);
        void Commit();
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct PropertyKey
    {
        public Guid FormatId;
        public uint PropertyId;
    }

    [StructLayout(LayoutKind.Explicit, Size = 24)]
    private struct PropVariant
    {
        [FieldOffset(0)] public ushort Type;
        [FieldOffset(8)] public nint Pointer;
    }

    private const ushort VtLpwstr = 31;

    /// <summary>
    /// Replaces the jump list with <paramref name="devices"/> (value for --device, menu text); an
    /// empty list removes it. Best effort: the shell may refuse (e.g. recent items turned off).
    /// </summary>
    public static void Update(string heading, IReadOnlyList<(string Value, string Text)> devices)
    {
        var exe = Environment.ProcessPath;
        if (exe is null)
        {
            return;
        }
        try
        {
            var list = (ICustomDestinationList)new DestinationListClass();
            uint slots;
            nint removed;
            var iidArray = new Guid("92CA9DCD-5622-4BBA-A805-5E9F541BD8C9"); // IObjectArray
            list.BeginList(&slots, &iidArray, &removed);
            if (removed != 0)
            {
                // the entries the user removed from the list: offered again the next time it is built
                Marshal.Release(removed);
            }
            if (devices.Count > 0)
            {
                var items = (IObjectCollection)new ObjectCollectionClass();
                foreach (var (value, text) in devices)
                {
                    nint unk = Marshal.GetIUnknownForObject(Link(exe, value, text));
                    try
                    {
                        items.AddObject(unk);
                    }
                    finally
                    {
                        Marshal.Release(unk);
                    }
                }
                nint name = Marshal.StringToCoTaskMemUni(heading);
                nint array = Marshal.GetIUnknownForObject(items);
                try
                {
                    list.AppendCategory(name, array);
                }
                finally
                {
                    Marshal.Release(array);
                    Marshal.FreeCoTaskMem(name);
                }
            }
            list.CommitList();
        }
        catch (Exception ex) when (ex is COMException or UnauthorizedAccessException or InvalidCastException)
        {
            ConsoleOutput.Write($"jump list: {ex.Message}");
        }
    }

    private static IShellLinkW Link(string exe, string value, string text)
    {
        var link = (IShellLinkW)new ShellLinkClass();
        nint path = Marshal.StringToCoTaskMemUni(exe);
        nint args = Marshal.StringToCoTaskMemUni($"--device \"{value}\"");
        nint title = Marshal.StringToCoTaskMemUni(text);
        try
        {
            link.SetPath(path);
            link.SetArguments(args);
            link.SetIconLocation(path, 0);
            // the menu text of a shell link is its title property
            var store = (IPropertyStore)link;
            var key = new PropertyKey { FormatId = new Guid("F29F85E0-4FF9-1068-AB91-08002B27B3D9"), PropertyId = 2 };
            var v = new PropVariant { Type = VtLpwstr, Pointer = title };
            store.SetValue(&key, &v); // copies the string
            store.Commit();
        }
        finally
        {
            Marshal.FreeCoTaskMem(title);
            Marshal.FreeCoTaskMem(args);
            Marshal.FreeCoTaskMem(path);
        }
        return link;
    }
}
