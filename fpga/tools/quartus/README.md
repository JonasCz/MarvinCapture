# Quartus II 11.0 under FEX-Emu (retired)

**Not used any more (2026-12-19):** FPGA builds run natively on the Linux build host through
`scripts/fpga-remote.sh` (docs/building.md "FPGA builds"); the OrbStack VM stays off. Kept for reference.

Quartus II 11.0 Web Edition (the last with Cyclone I) exists for Linux only as 32-bit x86; the 64-bit
build was Subscription Edition only. In the arm64 OrbStack VM `re` Rosetta runs x86-64 only, so the
binaries ran under OrbStack's qemu-i386. [FEX-Emu](https://fex-emu.com) runs them much faster and the
bitstreams are byte-identical (see "Benchmark").

`qfex` is the launcher; `quartus_map`, `quartus_fit`, `quartus_asm`, `quartus_sta`, `quartus_sh`,
`quartus_cdb` and `quartus_cpf` are links to it. The build scripts use this folder in place of
`~/altera/11.0/quartus/bin`. Without FEX installed (or with `QUARTUS_QEMU=1`) it runs the stock
launcher under qemu-i386.

## Setup in the VM (once)

FEX comes from its Launchpad PPA (`add-apt-repository` is not installed in the VM, so by hand):

```sh
orb -m re bash -c '
curl -fsSL "https://keyserver.ubuntu.com/pks/lookup?op=get&search=0xEDB98BFE8A2310DC9C4A376E76DBFEBEA206F5AC" |
  sudo tee /usr/share/keyrings/fex-emu.asc >/dev/null
printf "Types: deb\nURIs: https://ppa.launchpadcontent.net/fex-emu/fex/ubuntu\nSuites: noble\nComponents: main\nArchitectures: arm64\nSigned-By: /usr/share/keyrings/fex-emu.asc\n" |
  sudo tee /etc/apt/sources.list.d/fex-emu.sources >/dev/null
sudo apt-get update && sudo apt-get install -y --no-install-recommends fex-emu-armv8.4'
```

`fex-emu-armv8.4` matches the M1 (it has LSE atomics, RCPC, FlagM). The `fex-emu-binfmt32/64` packages are
not installed: qemu-i386 and Rosetta keep their binfmt entries, and `qfex` calls `FEX` directly. No x86
rootfs is needed: FEX uses the VM's own i386 multiarch libraries (the ones Quartus already needs).
Under FEX the dynamic linker prints a few "direct reference to protected function ... may break pointer
equality" warnings on every start (qemu-i386 does not); they do not change the output.

## Benchmark (2026-12-18, M1 Pro, dv image, same sources and seed)

| step | qemu-i386 | FEX |
|---|---|---|
| quartus_map | 152 s | 29 s |
| quartus_fit | 313 s | 199 s |
| quartus_asm | 5 s | 4 s |
| quartus_sta | 9 s | 5 s |

The FEX `dv.rbf` is byte-identical to the qemu one. The fitter gains least (probably x87 floating point,
which FEX emulates at full 80-bit precision; `FEX_X87REDUCEDPRECISION=1` was not tested). `qfex` turns on
FEX's disk code cache (`FEX_DISKCACHE=1`); its effect on warm runs was not measured, and a cold run's map
took 37 s instead of 29 s while filling it. Set `FEX_DISKCACHE=0` to turn it off.
