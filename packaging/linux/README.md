# Debian package

`scripts/package-linux.sh` builds `marvincapture_<version>_<arch>.deb` (CLI only;
there is no Linux GUI) into `build/linux-<arch>/installer/`. It runs
`scripts/build.sh --skip-gui` first unless `--skip-build` is given. Needs only
`dpkg-deb` (plus `objdump` and `strip` from binutils) on top of the build prerequisites.

| Installed | |
|---|---|
| `/usr/lib/marvincapture/` | `MarvinCaptureCLI`, `libmarvin-core.so`, `firmware/` (our FPGA images, see `scripts/app-images.sh`) |
| `/usr/bin/MarvinCaptureCLI` | symlink to the above (`$ORIGIN` rpath and the firmware lookup both use the real path) |
| `/usr/lib/udev/rules.d/60-marvincapture.rules` | device access for the five Marvin PIDs |
| `/usr/lib/udev/rules.d/60-marvincapture-cpu-dma-latency.rules` | `/dev/cpu_dma_latency` access |
| `/etc/security/limits.d/60-marvincapture.conf` | thread priority (rtprio 10, nice -10) for the `audio` group; from `limits-marvincapture.conf`, a conffile (goes with `apt purge`) |
| `/usr/share/doc/marvincapture/copyright` | DEP-5 |

`postinst`/`postrm` reload udev rules and re-trigger the devices (skipped without
a running udev). The only dependencies are libusb and glibc (the script computes
the glibc minimum from the binaries); FFmpeg is linked statically.
Recommended: libcurl (update check), rtkit and libdbus (thread priority for users outside the `audio` group).
