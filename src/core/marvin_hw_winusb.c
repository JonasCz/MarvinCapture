/*
 * Pinnacle Studio 500-USB open driver
 * Copyright (C) 2026 Jonas Cz.
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU Affero General Public License
 * for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

#include "marvin_hw_winusb.h"
#include "marvin_log.h"

#include <string.h>

long marvin_hw_find_handle_pair(const void *mem, size_t len,
                                int (*accept)(uintptr_t handle, uintptr_t next, void *user), void *user)
{
    const unsigned char *p = mem;
    for (size_t off = 0; off + 2 * sizeof(uintptr_t) <= len; off += sizeof(uintptr_t)) {
        uintptr_t h, next;
        memcpy(&h, p + off, sizeof(h));
        if (h == 0 || (h & 3) || h >= ((uintptr_t)1 << 24))
            continue;
        memcpy(&next, p + off + sizeof(h), sizeof(next));
        if (accept(h, next, user))
            return (long)off;
    }
    return -1;
}

#if defined(_WIN32)

#include <windows.h>

/* winusb.h, loaded at run time (as libusb does) so nothing new is linked */
typedef PVOID WINUSB_IFACE;
#define WINUSB_PIPE_TRANSFER_TIMEOUT 0x03
#define WINUSB_DEVICE_DESCRIPTOR 0x01

typedef BOOL (WINAPI *winusb_set_policy_fn)(WINUSB_IFACE, UCHAR, ULONG, ULONG, PVOID);
typedef BOOL (WINAPI *winusb_get_desc_fn)(WINUSB_IFACE, UCHAR, UCHAR, USHORT, PUCHAR, ULONG, PULONG);

static struct {
    winusb_set_policy_fn set_policy;
    winusb_get_desc_fn get_desc;
} g_wu;

static int load_winusb(void)
{
    if (g_wu.set_policy)
        return 1;
    HMODULE m = LoadLibraryExW(L"winusb.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m)
        return 0;
    g_wu.get_desc = (winusb_get_desc_fn)(void (*)(void))GetProcAddress(m, "WinUsb_GetDescriptor");
    winusb_set_policy_fn set = (winusb_set_policy_fn)(void (*)(void))GetProcAddress(m, "WinUsb_SetPipePolicy");
    if (!g_wu.get_desc || !set)
        return 0;
    g_wu.set_policy = set;
    return 1;
}

/* 1 if bytes [p, p+n) are committed readable memory of this process (no access fault). */
static int readable(uintptr_t p, size_t n)
{
    MEMORY_BASIC_INFORMATION mbi;
    if (!p || (p & (sizeof(void *) - 1)) || VirtualQuery((LPCVOID)p, &mbi, sizeof(mbi)) != sizeof(mbi))
        return 0;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
        !(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                         PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
        return 0;
    return p + n <= (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
}

struct probe {
    uint16_t vid, pid;
};

/* handle: a handle of this process to a device file (not a disk, console or pipe; events and
 * the like fail GetFileType); iface: a WinUSB interface handle whose winusb.dll record starts
 * with a pointer to the device record, which starts with that file handle (winusb.dll of
 * Windows 10 and 11). Only memory reads and queries; the descriptor comes from winusb.dll's
 * copy. */
static int accept_winusb_pair(uintptr_t handle, uintptr_t iface, void *user)
{
    struct probe *pr = user;
    HANDLE h = (HANDLE)handle;
    DWORD flags;
    if (!GetHandleInformation(h, &flags))
        return 0;
    SetLastError(0);
    if (GetFileType(h) != FILE_TYPE_UNKNOWN || GetLastError() != NO_ERROR)
        return 0;
    if (!readable(iface, sizeof(uintptr_t)))
        return 0;
    uintptr_t rec = *(const uintptr_t *)iface;
    if (!readable(rec, sizeof(uintptr_t)) || *(const uintptr_t *)rec != handle)
        return 0;
    UCHAR d[18];
    ULONG got = 0;
    return g_wu.get_desc((WINUSB_IFACE)iface, WINUSB_DEVICE_DESCRIPTOR, 0, 0, d, sizeof(d), &got) &&
           got == sizeof(d) && (uint16_t)(d[8] | d[9] << 8) == pr->vid &&
           (uint16_t)(d[10] | d[11] << 8) == pr->pid;
}

/* How much of libusb's device handle to search: struct libusb_device_handle (a lock, a list
 * link, the device, two ints) and the start of the Windows backend's data after it, where
 * interface 0's file and WinUSB handles are (104 and 112 bytes in on x64 with libusb 1.0.30).
 * The allocation is far bigger (the backend keeps 32 interfaces). */
#define HANDLE_SEARCH_BYTES 512

int marvin_hw_winusb_pipe_timeout(marvin_hw_device_t *dev, const uint8_t *eps, int n_eps, unsigned ms)
{
    if (!dev || !dev->handle)
        return 0;
    if (!load_winusb()) {
        marvin_logf(MARVIN_LOG_WARN, "pinnacle: winusb.dll not usable; no driver-side transfer timeout\n");
        return 0;
    }
    struct libusb_device_descriptor dd;
    if (libusb_get_device_descriptor(libusb_get_device(dev->handle), &dd) != 0)
        return 0;
    struct probe pr = { dd.idVendor, dd.idProduct };
    long off = marvin_hw_find_handle_pair(dev->handle, HANDLE_SEARCH_BYTES, accept_winusb_pair, &pr);
    if (off < 0) {
        marvin_logf(MARVIN_LOG_WARN, "pinnacle: libusb's WinUSB handle was not found; no driver-side "
                    "transfer timeout (a killed process may leave the device in use until replugged)\n");
        return 0;
    }
    WINUSB_IFACE iface;
    memcpy(&iface, (const unsigned char *)dev->handle + off + sizeof(uintptr_t), sizeof(iface));
    int set = 0;
    ULONG t = ms;
    for (int i = 0; i < n_eps; i++) {
        if (g_wu.set_policy(iface, eps[i], WINUSB_PIPE_TRANSFER_TIMEOUT, sizeof(t), &t))
            set++;
        else
            marvin_logf(MARVIN_LOG_WARN, "pinnacle: EP 0x%02x: PIPE_TRANSFER_TIMEOUT refused (%lu)\n",
                        eps[i], GetLastError());
    }
    marvin_logf(MARVIN_LOG_DEBUG, "pinnacle: driver-side transfer timeout %u ms on %d endpoint(s)\n", ms, set);
    return set;
}

#else

int marvin_hw_winusb_pipe_timeout(marvin_hw_device_t *dev, const uint8_t *eps, int n_eps, unsigned ms)
{
    (void)dev; (void)eps; (void)n_eps; (void)ms;
    return -1;
}

#endif
