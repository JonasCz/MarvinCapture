# Windows: the USB driver

MarvinCapture talks to the capture box through Windows' own generic USB driver, **WinUSB**. The
setup installs it for you: the component "USB driver (WinUSB) for all supported devices" is ticked
by default and covers the 500-USB, 510-USB, 700-USB, 710-USB and the Deluxe (USB vendor ID `2304`,
product IDs `0213`, `0223`, `0212`, `0224`, `0206`).

- **Box plugged in while the setup runs:** it switches to WinUSB right away.
- **Box not plugged in:** the driver is stored and Windows uses it the next time you plug the box in.

The setup logs what it did to `%TEMP%\MarvinCapture-driver-install.log`.

## When the box is not found

The device list in the app (or `MarvinCaptureCLI --list-devices`) says why a box cannot be used.
If it says there is no driver for the box:

1. Plug the box in and switch it on.
2. Run the MarvinCapture setup again, with the driver component ticked. It is safe to run it over
   an existing installation.
3. Unplug the box and plug it in again.

If it still does not work, the log above says which step failed.

## Going back to the Pinnacle driver

Uninstalling MarvinCapture (Settings > Apps) removes the WinUSB driver it installed and its
certificate; Windows then uses the Pinnacle driver again if that is installed. The Pinnacle
driver itself is never changed or removed. To keep WinUSB when uninstalling, run
`uninstall.exe /KEEPDRIVER`.

## Developers

### Checking the driver state

`scripts/driver-status.ps1` (read-only, no administrator rights needed, with or without the box plugged in)
lists every `USB\VID_2304&PID_*` device with its bound driver / service / INF, the Pinnacle packages in the
driver store, the "Pinnacle Marvin Bus 64" software device and any filter drivers. Windows remembers
devices it has seen: an unplugged box still shows its instance IDs with `Status: Unknown`.

### The Pinnacle driver packages

The vendor's "Pinnacle Video Driver" (12.1.0.029) installs several packages. Only one binds the box:

| INF (original name) | Matches | What it is |
|---|---|---|
| `MarvinAVS64.inf` | `USB\VID_2304&PID_0206` / `0212` / `0213` / `0223` / `0224` | the kernel function driver of the box (service `PinnacleMarvinAVS`, `MarvinAVS64.sys`, class Media, demand start). This is the one WinUSB replaces |
| `MarvinBus64.inf` | `root\MarvinBus` | a root-enumerated software device (service `MarvinBus`, runs from boot) that exposed the box's 1394 controller to Windows' 1394 / AV/C stack. Not bound to the USB device; it does not compete with WinUSB and needs no change |
| `pclebend64.inf`, `dvcaudio64.inf`, `dvcvideo64.inf` | other devices (Dazzle DVC10x, PID `021A`) | unrelated; leave alone |

The box is **not a composite device**: one configuration, one vendor-specific interface (class `0xFF`,
four alt settings), no `&MI_` suffix, so the whole device binds to one driver. No filter drivers sit on
it and no vendor user-mode service or tray app claims it.

### WinUSB by hand with Zadig

For a development machine without the setup (the setup does the same with libwdi, silently):

1. Plug the box in; check it enumerates as `USB\VID_2304&PID_0213` (or the model's PID).
2. Run Zadig (<https://zadig.akeo.ie/>) as Administrator.
3. **Options > List All Devices** (otherwise a device with a bound driver is hidden). Leave "Ignore Hubs
   or Composite Parents" as it is: the box shows as one plain entry. Two entries for it (one a composite
   parent) mean the descriptors changed: stop and check.
4. Pick the Pinnacle entry and confirm the USB ID `2304 xxxx`; target driver **WinUSB**; **Replace
   Driver**.
5. `scripts/driver-status.ps1` should show `WinUSB` bound.

Reverting: Device Manager > the device > Driver > Roll Back Driver, or Update Driver > Browse > Let me
pick, and choose the Pinnacle entry (`MarvinAVS64.inf` stays in the driver store). Windows Update is not
known to push the 2007 vendor package back; if it ever happens, the `ExcludeWUDriversInQualityUpdate`
policy or redoing the replace fixes it. An INF is always needed: the firmware that boots from the EEPROM
is the vendor's (ours is RAM-loaded only after the host has opened the box), so a Microsoft OS 2.0
descriptor cannot bind WinUSB automatically.

### libusb and WinUSB specifics

- Every endpoint is **bulk** (512-byte packets; four alt settings): no isochronous transfers, so WinUSB is
  the right backend and the libusbK isochronous question does not apply. Tested with libusb 1.0.30
  (MSYS2 UCRT64).
- `LIBUSB_ERROR_NOT_SUPPORTED` / access denied at open = the box is not on WinUSB (the vendor driver is
  still bound); `driver-status.ps1` shows which.
- The core sets WinUSB pipe policies itself: RAW_IO on the IN pipes while idle before the first read, off
  at the end (`marvin_hw_fpkt.c`, libusb's raw-I/O calls; the read size must fit the pipe's maximum raw
  I/O size); PIPE_TRANSFER_TIMEOUT 3000 ms on the OUT pipes after the last alt change, so a killed process
  does not leave the box "in use" (`marvin_hw_winusb.c`). Both seen working on a 510.
- Read sizes, threads and the Windows timer trap: [reference/core-runtime.md](reference/core-runtime.md#windows-specifics).
