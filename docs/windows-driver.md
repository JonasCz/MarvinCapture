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

Developer notes on the driver packages, the vendor driver and switching by hand:
[reference/windows-driver.md](reference/windows-driver.md).
