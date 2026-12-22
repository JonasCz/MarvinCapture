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

/*
 * Core USB access to the Marvin boxes (500-USB, 510-USB, 700-USB, 710-USB, MovieBox Deluxe; the
 * models are in pinnacle_model.h). See docs/reference/hardware.md for the reverse-engineering
 * background.
 *
 * This header exposes device open/close and the takeover (our FX2 firmware, the FPGA image of a
 * mode). Streaming lives in pinnacle_fpkt.h (the packet stream of our images).
 */

#ifndef PINNACLE_DEVICE_H
#define PINNACLE_DEVICE_H

#include "pinnacle_model.h"

#include <libusb-1.0/libusb.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PINNACLE_VID 0x2304

#define PINNACLE_INTERFACE_NUM 0
#define PINNACLE_ALT_SETTING_IDLE 0
#define PINNACLE_ALT_SETTING_OPERATIONAL 1

#define PINNACLE_EP_CONFIG_OUT 0x01 /* low-level config channel (I2C to SAA7113 + firmware handshake); our firmware: the EP1 protocol, fx2fw/include/fx2fw_proto.h */
#define PINNACLE_EP_CONFIG_IN  0x81
#define PINNACLE_EP_CMD_OUT    0x02 /* alt 0: FPGA load data (our firmware, optional); vendor-era name */
#define PINNACLE_EP_CMD_IN     0x84 /* replies/status for the command channel */
/* Our images' streaming set-up (our firmware, docs/reference/fx2-firmware.md#decisions): alt 3 = capture,
 * the 512-byte packet stream (src/engine/pin_fpkt.h) on both IN endpoints, EP2 and EP6 quad. */
#define PINNACLE_ALT_SETTING_CAPTURE 3
#define PINNACLE_EP_VIDEO_IN 0x82
#define PINNACLE_EP_AUDIO_IN 0x86

typedef enum {
    PINNACLE_OK = 0,
    PINNACLE_ERR_USB_INIT,
    PINNACLE_ERR_NOT_FOUND,
    PINNACLE_ERR_USB_OPEN,
    PINNACLE_ERR_USB_CONFIG,
    PINNACLE_ERR_USB_CLAIM,
    PINNACLE_ERR_USB_TRANSFER,
    PINNACLE_ERR_BITSTREAM_READ,
    PINNACLE_ERR_NOT_READY,
    PINNACLE_ERR_BUSY,          /* device/lock already held by another process */
    PINNACLE_ERR_LOCK,          /* pinnacle_lock.[ch]: OS lock primitive failed (not a BUSY case) */
    PINNACLE_ERR_NO_FX2_FIRMWARE, /* the unit's FX2 has no firmware running and the host-side download failed or its file is missing */
    PINNACLE_ERR_BAD_FD,        /* "fd:N": N is not an open USB device file descriptor of a supported model */
    PINNACLE_ERR_FD_UNSUPPORTED, /* "fd:N" on a platform / libusb that cannot wrap a file descriptor */
    PINNACLE_ERR_FD_REENUMERATE, /* "fd:N": the unit needs its FX2 firmware and then reappears as a new
                                    USB device, which a borrowed descriptor cannot follow (pinnacle_bringup.h) */
    PINNACLE_ERR_CANCELLED,     /* the bring-up was left early: *pinnacle_device_t.cancel was set */
} pinnacle_status_t;

const char *pinnacle_strerror(pinnacle_status_t status);

typedef struct {
    libusb_context *usb_ctx;
    libusb_device_handle *handle;
    int interface_claimed;
    const pinnacle_model_t *model; /* the table row of the opened unit (never NULL once open) */
    /* the unit's 1394 GUID (pinnacle_read_guid: our firmware's INFO block, or the vendor firmware's
     * "80 03 08" before our firmware takes over; the Deluxe's ID EEPROM) */
    int have_guid;
    uint32_t guid_hi, guid_lo;  /* the 1394 EUI-64 our node publishes */
    int fw_kind;                /* EP1 firmware, cached by pinnacle_read_guid: 0 not probed, 1 vendor, 2 ours */
    char guid_why[200];         /* why the last pinnacle_read_guid gave no GUID ("" when it did) */
    /* Optional bring-up progress: step is a short sentence, percent 0..100 or
     * -1 when the step has no measurable length. Called from the thread that
     * runs the bring-up. Survives pinnacle_open*(), which clears the rest, only
     * if set after it. */
    void (*progress)(void *user, const char *step, int percent);
    void *progress_user;
    /* Optional: once *cancel is non-zero, the bring-up (pinnacle_bringup.h)
     * return PINNACLE_ERR_CANCELLED at their next wait or step instead of finishing, so a
     * caller that closes the device or switches the input does not wait for the whole
     * bring-up (up to ~10 s for the FX2 restart, longer on a unit that stopped answering).
     * Same lifetime rule as progress. */
    volatile int *cancel;
    /* the DV source on the bus, set by the session's DV link (src/engine/pin_dvlink.h) */
    uint16_t camera_node;      /* 0xffc0 | node number, 0 if none found */
    /* the camera's name from its configuration ROM (p1394_read_identity()), "" if it has none */
    char camera_vendor[64];
    char camera_model[64];
    uint32_t camera_vendor_id, camera_model_id;  /* IEEE company id / model id, 0 if unknown */
    int node_count;            /* nodes on the 1394 bus, us included (0 = not scanned) */
    int iso_channel;           /* channel IR context 0 listens on */
    int pcr_connected;         /* we hold a point-to-point connection on oPCR[0] */
    char progress_last[96];    /* last step pinnacle_progress() logged (debug log), "" = none */
    uint64_t progress_ms;      /* monotonic ms when it was logged */
    /* 1: opened from a file descriptor the caller owns ("fd:N", pinnacle_open_by_id; sys_fd is
     * N): libusb wraps it and never closes it, and the unit cannot be found again by
     * enumerating (Android). 0: opened by enumeration. */
    int from_fd;
    int sys_fd;
    /* EP 0x81 between the EP1 client of our firmware and the read loop (pinnacle_ep1.h); made by
     * pinnacle_fx2fw_attach, freed by pinnacle_close. NULL: no sharing (synchronous reads only) */
    struct pinnacle_ep1 *ep1;
} pinnacle_device_t;

/* Reports a bring-up step to the progress callback (if set) and logs it at
 * debug level, with the time since the previous step; a step repeated with a
 * new percentage is logged once. */
void pinnacle_progress(pinnacle_device_t *dev, const char *step, int percent);

/* Finds and opens the device, claims the vendor-class interface. Does not touch alt settings or
 * upload anything yet: pinnacle_bringup_open() (our firmware) next. device_id is a port-path id as
 * reported by pinnacle_enumerate() (src/core/pinnacle_enum.h), e.g.
 * "usb:1-4.2". NULL or "first" opens the first supported device found,
 * (the first supported model libusb finds).
 * Returns PINNACLE_ERR_NOT_FOUND if no device matches, PINNACLE_ERR_BUSY if
 * a matching device exists but another process (or driver) already has it
 * open -- see pinnacle_lock.h for the cross-process story; this is only the
 * libusb-level ACCESS/BUSY fallback for a caller that opens without taking
 * that lock first.
 *
 * "fd:N" opens the device behind file descriptor N, a usbfs node the caller
 * already opened (Android: UsbDeviceConnection.getFileDescriptor(); Termux:
 * termux-usb). No enumeration: libusb wraps the descriptor
 * (libusb_wrap_sys_device), the model comes from its device descriptor. The
 * caller keeps N open until pinnacle_close() returns; libusb never closes it.
 * Linux/Android only; PINNACLE_ERR_FD_UNSUPPORTED elsewhere or with a libusb
 * older than 1.0.24, PINNACLE_ERR_BAD_FD for anything that is not an open
 * descriptor of a supported model. */
pinnacle_status_t pinnacle_open_by_id(pinnacle_device_t *dev, const char *device_id);

/* pinnacle_open_by_id() to identify the unit only (its GUID for a device list or a lookup by
 * serial: pinnacle_identify_guid), PASSIVE: a unit that is configured already gets no
 * SET_CONFIGURATION (Linux and Windows send one on the wire even for the same value, and our
 * firmware raises PA3 on it, which stops a running image: hardware 2026-12-19); nothing else is
 * sent either (claiming the interface sends no SET_INTERFACE). An unconfigured unit is configured
 * (it had a bus reset since, which raised PA3 already). Only for reads with no side effect; an
 * open that drives the unit uses pinnacle_open_by_id (PA3 high on every open: bring-up). */
pinnacle_status_t pinnacle_open_by_id_passive(pinnacle_device_t *dev, const char *device_id);

/* The open's configuration steps, through ops so a test can record them: passive 0 sends
 * SET_CONFIGURATION 1 and claims; passive 1 reads the configuration first and sends
 * SET_CONFIGURATION only when it is 0 (unconfigured) -- not when it is 1, nor when it cannot be
 * read. The ops return libusb codes; BUSY maps to PINNACLE_ERR_BUSY. */
typedef struct {
    int (*get_configuration)(void *user, int *config);
    int (*set_configuration)(void *user, int config);
    int (*claim_interface)(void *user, int ifc);
} pinnacle_claim_ops_t;
pinnacle_status_t pinnacle_claim_steps(const pinnacle_claim_ops_t *ops, void *user, int passive);

/* Selects alt 2 or 3 again although it may be the current one, so that our firmware runs its alt set-up
 * (FIFORESET: packets left in the endpoint FIFOs are gone; data toggles reset). Goes through the other of
 * the two: Windows (WinUSB) answers a SET_INTERFACE for the alt already selected with success and sends
 * nothing to the unit (measured 2026-12-22), Linux sends it. Through 3 / 2 and not alt 0, which gives the
 * Deluxe a mode-line combination never used with the FireWire chip active. No transfer may be in flight.
 * libusb resets the WinUSB pipe policies (pinnacle_winusb_pipe_timeout again after it).
 * Returns a libusb code (LIBUSB_ERROR_INVALID_PARAM for another alt). */
int pinnacle_reselect_alt(libusb_device_handle *handle, int alt);

/* Parses "fd:N" (N a decimal number >= 0). Returns 1 and sets *fd for that
 * form, 0 if device_id does not start with "fd:" at all, -1 if it does but N
 * is missing or not a number. */
int pinnacle_parse_fd_id(const char *device_id, int *fd);

/* Checks an "fd:N" id without opening anything: PINNACLE_OK for an id of another form or a
 * descriptor that is open, PINNACLE_ERR_BAD_FD for a malformed id or a closed descriptor,
 * PINNACLE_ERR_FD_UNSUPPORTED where this build cannot open descriptors (Windows, macOS,
 * libusb < 1.0.24). */
pinnacle_status_t pinnacle_check_fd_id(const char *device_id);

/* Releases the interface (if claimed) and closes the device. Safe to call
 * on a zero-initialised or partially-opened dev. */
void pinnacle_close(pinnacle_device_t *dev);

/* 1 if the open unit still answers a standard GET_STATUS on EP0 (handled by
 * the FX2 itself, so it works whatever the FPGA is doing), 0 if it is gone
 * (unplugged, powered off). For telling a vanished device from a transfer
 * that failed for another reason. */
int pinnacle_device_responds(pinnacle_device_t *dev);

/* Following a unit across a re-enumeration on the same port (the FX2 dropped off USB and came
 * back, e.g. the vendor firmware after a 0xA0 CPUCS release). pinnacle_device_port: the open
 * unit's port-path id ("usb:<bus>-<port>..", as pinnacle_enumerate reports) and USB address
 * (0 ok, -1 for an "fd:N" unit, which cannot be found again). pinnacle_port_present: 1 and the
 * address when a supported unit is at that port path now, else 0. pinnacle_reopen_at_port:
 * drops dev's handle (closed, interface released) and opens the unit at that port path again
 * (SET_CONFIGURATION 1, claim), as the tail of pinnacle_open_by_id; dev->usb_ctx, the progress /
 * cancel hooks and the rest of dev are kept, the cached firmware kind is cleared. */
int pinnacle_device_port(pinnacle_device_t *dev, char *id, size_t cap, int *usb_address);
int pinnacle_port_present(pinnacle_device_t *dev, const char *id, int *usb_address);
pinnacle_status_t pinnacle_reopen_at_port(pinnacle_device_t *dev, const char *id);

/* Reads the unit's 1394 GUID ("80 03 08" on the config channel) and nothing
 * else, so a device list can show a stable per-unit id before anyone has
 * brought the device up. The EZ-USB side answers it without the power-up
 * sequence and without an FPGA design (checked on the rig with a warm
 * device, and a normal bring-up afterwards is unaffected). dev must be open
 * (pinnacle_open_by_id); the caller should hold the device's pinnacle_lock
 * so this never runs under another process's capture. */
pinnacle_status_t pinnacle_read_guid(pinnacle_device_t *dev, uint32_t *guid_hi, uint32_t *guid_lo);

/* Identifies a unit without disturbing it: pinnacle_open_by_id_passive, pinnacle_read_guid,
 * pinnacle_close. With our firmware the read is PROBE + INFO on EP1 (neither moves a pin), with the
 * vendor firmware its config-memory read 80 03 08. The caller holds the unit's pinnacle_lock.
 * PINNACLE_ERR_BUSY / PINNACLE_ERR_USB_CLAIM: open elsewhere. */
pinnacle_status_t pinnacle_identify_guid(const char *device_id, uint32_t *guid_hi, uint32_t *guid_lo);

/* MovieBox Deluxe: the per-unit GUID is in its C0 ID EEPROM (7-bit I2C 0x50, 24C01, 1-byte
 * addressing; docs/reference/fx2-firmware.md#deluxe-id-eeprom-read): 0x74-0x77 the GUID's low word,
 * 0x78-0x7B its high word (Pinnacle OUI 00308d + 12), both big-endian, 0x7C-0x7F the low word
 * again (0x70-0x73 hold the box label's first 9 digits). pinnacle_read_guid reads it: with the
 * vendor firmware through its I2C op 02 (two 8-byte random reads at 0x74 and 0x78), with ours
 * through I2C_READ (the Deluxe build's one read-only EEPROM exception). There is no fallback (owner
 * 2026-12-19): when the EEPROM cannot be read or holds no valid GUID, pinnacle_read_guid fails with
 * the reason in dev->guid_why and the open is refused (the old constant, FX2 RAM 0x78, is the same on
 * every Deluxe: two units on one FireWire bus would clash). A blank Deluxe (no firmware yet) has no
 * GUID until our firmware runs: the device list shows it without a serial. */
#define PINNACLE_DELUXE_EE_ADDR8 0xA0   /* 8-bit write address of the ID EEPROM */
#define PINNACLE_DELUXE_EE_GUID  0x74   /* first GUID byte */
#define PINNACLE_DELUXE_EE_LEN   12     /* 0x74-0x7F: low word, high word, low word again */
/* Parses ee = EEPROM bytes 0x74-0x7F into guid_hi/guid_lo in the stored byte order every other
 * model reports (dev->guid_hi/lo: low word first, each little-endian, e.g. the 500's
 * fb82ad03:128d3000 for GUID 00308d12:03ad82fb). 0 = ok; -1 if the two copies of the low word
 * differ or a word is all 0 / all 1 (blank or unreadable part). */
int pinnacle_deluxe_guid_parse(const uint8_t ee[PINNACLE_DELUXE_EE_LEN], uint32_t *guid_hi, uint32_t *guid_lo);
/* The Deluxe's GUID from its EEPROM read: read_ok = the 12 bytes came (ee valid). 0 with the GUID as
 * pinnacle_deluxe_guid_parse gives it; -1 with the reason in why (may be NULL): not read, or not a
 * valid GUID. No fallback. */
int pinnacle_deluxe_guid_from_ee(int read_ok, const uint8_t ee[PINNACLE_DELUXE_EE_LEN], uint32_t *guid_hi,
                                 uint32_t *guid_lo, char *why, size_t why_cap);

#ifdef __cplusplus
}
#endif

#endif /* PINNACLE_DEVICE_H */
