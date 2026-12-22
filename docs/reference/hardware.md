# The hardware, as reverse-engineered

The Pinnacle Studio 500-USB (`USB\VID_2304&PID_0213`, codename **Marvin-Lite**)
is a ~2005 USB 2.0 box with a FireWire port and analog inputs. It contains a
Cypress **CY7C68013A (FX2LP)** USB controller and an **Altera Cyclone EP1C3
FPGA**, plus an SAA7113H video decoder and an AC'97 audio codec on the analog
side. Everything below was worked out by watching the vendor driver with usbmon
and by reading its decompiled code; how the driver uses it is in the other docs.

> **Since 2026-12-19 the app no longer uses the vendor FX2 firmware or the vendor FPGA
> bitstreams.** It loads our own FX2 firmware into the FX2's RAM and our own FPGA images
> ([startup.md](startup.md)). The board facts here still hold; what is said about the vendor
> firmware, bitstreams and their protocol is reverse-engineering reference.

## Models

All Marvin-family units use VID `0x2304`. The core has one model table
(`src/core/pinnacle_model.c`, row = PID, name, supported flag, decoder I2C address,
EEPROM layout family, FX2 board (which build of our firmware), analog out); nothing else
hard-codes a PID. Which FPGA image a mode takes is in `src/core/pinnacle_mode.c`.
The vendor driver (`MarvinAVS64.sys`) branches on the PID in a few places; where
it treats two PIDs alike they share a row's behaviour here.

|  | PID | internal name | product | status |
|---|---|---|---|---|
| <a href="images/500-usb.jpg"><img src="images/500-usb.jpg" width="80" alt="Studio 500-USB"></a> | `0213` | Marvin-Lite | Studio **500-USB** | supported, tested |
| <a href="images/510-usb.jpg"><img src="images/510-usb.jpg" width="80" alt="Studio 510-USB"></a> | `0223` | Marvin-510 | Studio **510-USB** | supported; tested with the vendor firmware (Windows: bring-up, DV capture, deck control, stdout streaming) and with ours |
| <a href="images/700-usb.jpg"><img src="images/700-usb.jpg" width="80" alt="Studio 700-USB"></a> | `0212` | Marvin-CR | Studio **700-USB** | supported, tested |
| <a href="images/710-usb.jpg"><img src="images/710-usb.jpg" width="80" alt="MovieBox Plus 710-USB"></a> | `0224` | Marvin-710 | **MovieBox Plus / 710-USB** | supported; tested with the vendor firmware; ours untested, but the board is the 510's with video out populated (same chips: [iXBT review, 2007](https://www.ixbt.com/divideo/movie-box.shtml)) |
| <a href="images/moviebox-deluxe.jpg"><img src="images/moviebox-deluxe.jpg" width="80" alt="MovieBox Deluxe"></a> | `0206` | Marvin-classic | **MovieBox Deluxe** | supported, tested; it boots blank and the host loads our FX2 firmware into RAM (see below) |

**Board families** (owner, 2026-12-18): four.
- **Classic** = MovieBox Deluxe (`0206`): 100-pin FX2 (CY7C68013, 8 KB RAM), firmware RAM-loaded by the
  host, FW323 PHY; its LED is driven straight from a power rail (not controllable); FX2 PC6 (pin 63)
  senses USB 5 V through a resistor divider.
- **500** (`0213`): no video out, no LED.
- **700** (`0212`): video out (ADV7179). **FX2 PA1 = the FPGA / analog power enable, active low** (A/B
  measured 2026-12-18): vendor boot PA1 = 1 (unpowered), its `0c 01` sets PA1 = 0, `0c 00` back to 1.
  The front LED only shows that rail: it is **not separately controllable** (a PWM on PA1 browned out
  the FPGA). Our firmware switches it with its POWER op (`MarvinFpgaTool fw-power`).
- **510 / 710** (`0223` / `0224`): **one PCB; the 710 has the video-out parts populated, the 510 not**. Both have an LED; whether it, too, only shows a PA1 power rail is unknown
  (owner to confirm). PA1 is the power enable on all four EEPROM-booted models (one firmware
  image; measured on the 700 and the 500 (`fw-power cycle`, 2026-12-18); the 510 runs our firmware and images;
  the 710 is untested with our firmware, but it is the 510's PCB with the video-out parts populated, so almost certainly the same;
  the iXBT review of the MovieBox Plus USB (2007) shows that board with the EP1C3, an FW3226, the EMP202 and the SAA7113, bus
  powered, a steady green LED while in use, composite / S-video / audio out).
  The owner's rule: the 710 is supported like the 700 (same features, other board layout), the 510 like
  the 500.

The other PIDs in the vendor driver (`0x20a`, `0x20b`, `0x211`
Pro) are not in the INF's list for this driver and are not handled.

**Bitstreams** (the vendor driver, for reference): `MarvinAVS64.sys` embeds one OHCI, one Render and
one Capture bitstream and uses them for every PID except `0x211`. The app no longer uses them: it
loads our own FPGA images (dv, acap, araw, aplay; `src/core/pinnacle_mode.h`, checked against the
hash manifest) from `firmware/` next to the core library, with our own FX2 firmware.

**Capability word** (vendor `FUN_00019588`; nibble 0 = decoder type, nibbles 1 and 2 = two
further chip objects, probably the analog output side and the audio part):
`0x101` for 0213 and 0223, `0x111` for 0212, 0224
and 0206. The extra nibble on the 700/710/Deluxe instantiates one more I2C chip
object (address `0x54`), apparently on the analog output side. Nothing the
capture path uses depends on it; the extra inputs and outputs of the 700-USB
are not driven by this project. The decoder is at I2C `0x4a` on all of them.

**700-USB, 710-USB** (`0212`, `0224`): every PID branch found
(`0x212`/`0x213`/`0x223`/`0x224` in one `if`) treats them like the 500-USB:
the `0c` power-up, the `80 <idx> 08` configuration-memory reads, the GUID,
`MarvinCR_000.bix`. No difference was found, so they run the 500-USB's code
unchanged.

**MovieBox Deluxe** (`0206`, "classic" firmware): differs from the CR family
in the config channel (the model table marks it by its FX2 board, `PINNACLE_MODEL_FX2_DELUXE`):

- no `0c` power-up and no `80 <idx> 08` reads (the vendor driver only sends them
  for 0212/0213/0223/0224).
- the identity (the GUID that goes into the 1394 config ROM) is in its ID EEPROM at I2C
  `0xA0`, sub-addresses `0x74` / `0x78`. The vendor driver reads it as eight single-byte FX2
  vendor requests `0xA0`, wValue `0x78 + i` (`FUN_0002cb5c`, else branch); the core reads it
  before the takeover through the vendor firmware's I2C op `02` and cross-checks the two copies
  (`deluxe_ee_vendor`, `pinnacle_deluxe_guid_parse` in `src/core/pinnacle_device.c`). The CR
  family's GUID is the vendor firmware's `80 03 08` (`read_guid_vendor`).
- the vendor driver sends the `07 00` probe first; if it is not answered `07 01`
  it assumes a blank FX2 and downloads firmware (embedded image at VA `0x49720`
  of the driver, 0x1350 bytes, or `Marvin_000.bix` / `MarvinCR_000.bix`) with
  vendor request `0xA0` over EP0, CPUCS (`0xE600`) held in reset, 512-byte
  blocks at wValue = block * 512, then CPUCS = 0, ~50 ms settle after each
  CPUCS write (**code**, `FUN_0002bf8c`). The vendor driver also recognises a
  blank FX2 at 04b4:8613; we do not claim that PID (it would hijack other
  Cypress devices), the trigger is the failed `07 00` probe on 2304:0206.
  This was implemented in `pinnacle_ensure_fx2` (`src/core/pinnacle_fx2.c`, with the vendor
  image shipped as `firmware/fx2-marvin.bin`; both removed 2026-12-19): download,
  close, re-open the same USB port path, retry the probe for up to 10 s. The core now
  RAM-loads our own Deluxe firmware the same way and follows the unit on its port
  (`pinnacle_bringup_open`, [startup.md](startup.md#the-open-path)); the vendor download
  below is reference.
  Verified on a MovieBox Deluxe (2026-11-28): the unit re-enumerates with the
  same PID on the same port and answers the probe about 2-3 s after the
  download. Its descriptors after the download are the 500-USB's (below).
  While it is off the bus the core keeps listing it for the window whose
  session is bringing it up (`pin_enumerate`), so a GUI does not drop and
  reopen it. The device list shows no serial for a cold unit: the GUID is
  read by the bring-up, not by the list probe. A unit that never comes back fails
  bring-up with `PINNACLE_ERR_NOT_FOUND` ("replug it").
  The 500/510 boot from EEPROM and never need this.

  **Bench, 2026-12-18 (hardware round 8, `build/hw-tests-2026-12-18-r8/`, vendor path only):** a
  second Deluxe unit on macOS, behind a hub (`usb:1-1.3`). Cold it enumerates as 2304:0206 with no
  product string; the `07` probe fails (`LIBUSB_ERROR_NOT_FOUND`), `fx2-marvin.bin` (4,944 bytes) goes
  down in 110 ms and the unit answers again after 1.8 s, same PID and port, iProduct "Pinnacle High
  Speed USB Device", bcdDevice 0, no serial string (the device list keeps showing `-`). Then: SAA7113
  at `0x4a` (chip version 11), Capture bitstream and analog bring-up clean; OHCI bitstream and 1394
  link clean; Render bitstream + `MarvinPlayoutAnalog` play out with **both audio channels**;
  `MarvinPlayoutDV` (virtual deck) transmits DV PAL and NTSC bit-exactly to a 500-USB.
  **The GUID it publishes is the constant `ffff0101 0909a4a4`** (config ROM quadlets 3-4), not the
  `ff400100 0902a400` predicted from the RAM contents ([fx2-firmware.md](fx2-firmware.md#deluxe-build)
  section 2): every single-byte `0xA0` read at an odd address returns the byte of the even address
  below it (0x78 `ff`, 0x7A `01`, 0x7C `09`, 0x7E `a4`), consistent with "0xA0 reads start on an even
  address". Every Deluxe therefore published this same GUID; two on one bus would collide.
  **Fixed in the core (2026-12-18, round 10 finding, not yet run on the device):** the unit's own GUID is
  in its small C0 ID EEPROM (24C01 at I2C 0x50): low word at 0x74 (repeated at 0x7C), high word
  `00308d12` at 0x78, both big-endian; 0x70 holds the box label's first 9 digits. The core reads it
  read-only (vendor firmware: I2C op 02 random reads; our firmware: its Deluxe build's one read-only
  EEPROM exception) and uses it for the device list / `-d` (`...42523646` for label
  `203560741542523646`), the lock record, our firmware's INFO stash and the 1394 GUID (FW323 PCI config
  70/74, in the vendor driver's order: the 32-bit halves swapped against IEEE EUI-64, so a box the vendor
  driver ran on already holds our value; owner 2026-12-19). If the read fails the open is refused (owner 2026-12-19; no fallback to the constant)
  ([fx2-firmware.md](fx2-firmware.md#deluxe-id-eeprom-and-guid)).

  **Bench, 2026-12-18 (round 9, our FX2 firmware 0.4 on the Deluxe; `build/hw-tests-2026-12-18-r9/`,
  details in [fx2-firmware.md](fx2-firmware.md#hardware-results)):** our Deluxe
  images (minimal and full) RAM-load and re-enumerate (~2 s) with descriptors byte-identical to the
  vendor's; the core's `07 00` probe gets no `07 01` from ours, so any normal bring-up RAM-loads the
  vendor firmware again (no replug needed). Board facts measured: **FX2 PE7 = FPGA nSTATUS, PE6 =
  CONF_DONE** (the UART1 loader on TXD1 / PE4 works, ~0.6 s per image over EP2); REVID 04; the
  **FPGA side equals the 500's** (pin monitor: FD bus and both FIFO endpoints error-free, every pad at
  the same level; LLC 27 MHz; only difference: the AC'97 BIT_CLK runs, 12.288 MHz, as the Deluxe's
  vendor boot releases the codec reset); **the ADV717x encoder answers at I2C 0x54** (the 500 NACKs);
  the **FW323 PHY has 3 ports** (self-ID); the FW323's GUID registers keep the vendor-written value
  until power is lost (no power switch on this board: replug). Our aplay image plays bars and audio on
  both channels (500-captured, -24 dBFS, 68-74 dB separation), identical in channel mapping to the
  vendor playout.

**510-USB** (`0223`): in every PID branch of the vendor driver that was found,
`0x223` is handled exactly like `0x213`: same capability word, same embedded
bitstreams (OHCI, Render, Capture; only `0x211`, the Pro, has its own files),
same config-memory GUID read, same decoder I2C address `0x4a`, same
`MarvinCR_000.bix` for a blank FX2 (not needed: the unit enumerates with its
EEPROM firmware, iProduct "Pinnacle High Speed USB Device"). Descriptors and
alternate settings are identical to the 500-USB. Confirmed on a real unit:
config-channel handshake, both bitstream loads, GUID read, 1394 link up
(`NodeID 0xc000ffc0`, one node), SAA7113 answering at `0x4a` (no signal).
Its Linux id shows as "DazzleTV Sat BDA Device" in `lsusb` (the PID is shared
with a different Pinnacle product name in the USB id database).

## USB descriptors

One configuration (300 mA, bus powered), one interface of class **0xFF
(vendor-specific)** with **four alternate settings**. **Every endpoint is bulk,
512-byte max packet: there is no isochronous endpoint at all.** Bulk transfers
are retried by the host controller, so losslessness is a property of the
transport, and WinUSB/libusb support is straightforward.

| Alt | Endpoints | Use |
|---|---|---|
| 0 | 0x01 OUT, 0x81 IN, 0x02 OUT | idle / config channel and bitstream upload |
| 1 | 0x01, 0x81, 0x02, **0x84 IN, 0x06 OUT, 0x88 IN** | **DV/HDV**: the operational setting for the OHCI design |
| 2 | 0x01, 0x81, 0x02, 0x06 OUT | **analog playout** with the Render design: video on bulk EP 0x02, audio on bulk EP 0x06 (see [fpga-aplay.md](fpga-aplay.md#vendor-render-design-notes)); DV/HDV is not sent here (the vendor transmits it on EP 0x06 in alt 1; see [playout.md](playout.md)) |
| 3 | 0x01, 0x81, **0x82 IN, 0x86 IN** | **analog capture**: video on 0x82, audio on 0x86 (our images and firmware: [audio routes](stream-format.md#audio-routes)) |

The endpoint numbers 1, 2, 4, 6, 8 are exactly the FX2's endpoint set (EP1 plus
the four large slave-FIFO endpoints), consistent with the FX2 doing plain FIFO
streaming and the FPGA doing all the framing.

### Endpoint roles

| Endpoint | Dir | Role |
|---|---|---|
| EP0 | ctrl | Descriptors, `SET_CONFIGURATION`, `SET_INTERFACE`. **No vendor-class requests, ever.** |
| **0x01 / 0x81** | OUT/IN | Config channel. Opcode-prefixed: `01`/`02` are I2C write/read (SAA7113 at 0x4a), `80` reads configuration memory, `05`/`06` report FPGA-loader status. See [analog.md](analog.md). |
| **0x02** | OUT | The **FPGA bitstream upload**, then the **1394 command channel** (OHCI register and transaction messages). |
| **0x84** | IN | Replies and status for the EP 0x02 command channel. |
| **0x88** | IN | **The DV/HDV stream.** The FPGA's OHCI isochronous-receive DMA, tunnelled over USB. |
| 0x82 / 0x86 | IN | Analog video / audio (alt 3). |

## Initialisation

```
SET_CONFIGURATION 1 → SET_INTERFACE alt 0
  → config-channel bring-up on EP 0x01/0x81
  → 78,422-byte FPGA bitstream on EP 0x02 OUT (17408 + 16384×3 + 11862)
  → SET_INTERFACE alt 1 (DV/HDV) or alt 3 (analog)
```

Two facts that shrank the work:

- **There is no host-side FX2 firmware download.** Not one vendor-class control
  request appears anywhere, even on a cold boot. The FX2 boots from its own
  EEPROM, so there is no 8051 blob to extract or redistribute.
- **The FPGA bitstream is a static blob**, not negotiated or parameterised, so
  the driver simply replays it: 78,422 bytes, Altera Cyclone EP1C3 `.rbf`.
  There are three (OHCI for DV/HDV, Capture for analog, Render for analog
  output); see [analog.md](analog.md#three-fpga-bitstreams-the-key-to-analog).
  The OHCI one has MD5 `3888c23c9bcc81c88964c45d981a0b68`. They are Pinnacle's
  copyright and are no longer shipped or used (removed 2026-12-19).

## What the FPGA is

**It implements a standard OHCI-1394 host controller**, and EP 0x88 carries its
isochronous receive DMA tunnelled over USB. The stream is not raw DV: two layers
of framing sit on top of the DIF data (variable-length type-9 messages, then
OHCI buffer-fill records holding IEC 61883 CIP packets). Strip both and you get a
byte-exact DV elementary stream (a DIF sequence is 150 × 80 = 12,000 bytes;
10 sequences per NTSC frame, 12 per PAL). The framing, the command word format
and the register usage are in [host-1394.md](host-1394.md); the bring-up sequence
in [startup.md](startup.md); AV/C deck control in [deck-control.md](deck-control.md);
HDV in [hdv.md](hdv.md).

DIF header blocks are `byte0 == 0x1f`, `byte1 == (Dseq<<4)|0x07`, `byte2 == 0x00`.
Matching only `1f 07 00` finds sequence 0 alone and undercounts ~10×.

## Things worth knowing

- **The device is completely silent when idle**: no keepalive. An empty capture
  means nothing is streaming, not that the tooling failed.
- **The command channel blocks while EP 0x88 has an unread backlog**, so anything
  written to EP 0x02 while the receive context is running must keep reading
  EP 0x88 too. It is the single most load-bearing fact about the command channel.
- **An FPGA that did not come up needs a physical USB power cycle**; a warm
  reboot does not cut VBUS ([usage.md](../usage.md)).
- **The 1394 connection is managed properly**: the camera node is found by reading
  each node's oMPR, the oPCR is read and compare-swapped, receive listens on
  the channel the plug reports, and it is released on stop. A bus reset
  *during* a capture (cable moved, camera switched off and on, another node
  added) ends the capture with an error dialog ("the FireWire connection to
  the camera was interrupted"), because frames are lost while the plug is
  connected again; carrying on in the same file would hide a loose cable.
  The stream is then restarted as when idle (link init, find the camera,
  connect its plug: its node number may have changed). See
  [usage.md](../usage.md#when-a-capture-stops-by-itself). **Untested**: no camera
  was attached when this was written.
