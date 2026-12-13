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
 * Model table: one row per Marvin-family unit (USB VID 0x2304), the single
 * place that says which PIDs exist, what they are called, whether this
 * driver drives them, which FPGA bitstreams they take and how they differ
 * in behaviour. Nothing else in the core may hard-code a PID.
 *
 * Where the rows come from: marvinavs64.inf (docs/analog.md, "Models") and
 * the PID branches in the vendor driver (docs/hardware.md, "Models").
 */

#ifndef PINNACLE_MODEL_H
#define PINNACLE_MODEL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t pid;               /* under VID 0x2304 */
    const char *name;           /* "Pinnacle Studio 500-USB" */
    int supported;              /* 1 = the core opens and drives it */
    const char *dv_bitstream;   /* file name in firmware/: DV/HDV (OHCI) design */
    const char *analog_bitstream; /* file name in firmware/: analog capture design */
    uint8_t decoder_i2c;        /* 7-bit I2C address of the SAA7113-class video decoder */
    /* 1 = "Marvin-CR" firmware family (500/510/700/710): the config channel
     * has the 0c power-up and 80 <idx> 08 configuration-memory reads. 0 =
     * the older "classic" firmware (MovieBox Deluxe), which has neither: the
     * vendor driver skips both and reads the identity with FX2 vendor
     * request 0xA0 instead (pinnacle_device.c). */
    int cr_config;
    /* File name in firmware/ of the FX2 (USB controller) image the host must
     * download when the unit boots without firmware (probe "07 00" not
     * answered "07 01"), or NULL for the models that boot from EEPROM
     * (pinnacle_ensure_fx2, pinnacle_fx2.h). */
    const char *fx2_firmware;
    /* 1 = the warm-start detection (pinnacle_probe_fpga, docs/startup.md "Warm
     * start") was verified on this model: a design already in the FPGA may be
     * reused instead of uploaded again. Only the 500-USB and 510-USB. */
    int warm_ok;
    /* 1 = has the ADV7179 video encoder and takes the Render design (pinnacle_render.c): analog
     * video out (MarvinPlayoutAnalog). The 500-USB and 510-USB have no analog outputs. */
    int analog_out;
} pinnacle_model_t;

extern const pinnacle_model_t pinnacle_model_table[];
extern const int pinnacle_model_table_count;

/* Looks up a PID (under VID 0x2304). NULL if it is not a known Marvin model. */
const pinnacle_model_t *pinnacle_model_lookup(uint16_t pid);

/* 1 if the model can be driven through a USB file descriptor someone else
 * opened (pin_open("fd:N"): Android's UsbManager, termux-usb), 0 if not yet.
 * The one place that decides it, from the table: a model with an FX2 image
 * (fx2_firmware, the MovieBox Deluxe) drops off the bus after the download and
 * comes back as a new USB device, which needs a new descriptor from the app
 * (see pinnacle_ensure_fx2). */
int pinnacle_model_fd_ok(const pinnacle_model_t *model);

/* What a playout program sends out through a unit. */
typedef enum {
    PINNACLE_OUT_DV = 0,        /* DV / HDV over FireWire (MarvinPlayoutDV): the OHCI design */
    PINNACLE_OUT_ANALOG,        /* analog video and audio (MarvinPlayoutAnalog): the Render design */
} pinnacle_output_t;

/* The one place that says which units can do an output: 1 if the model with this PID is driven
 * by the core and has what the output needs, 0 for a PID that is not in the table, a sibling the
 * core does not drive, or a model without it (analog out: not the 500-USB / 510-USB). */
int pinnacle_model_can_output(uint16_t pid, pinnacle_output_t kind);

#ifdef __cplusplus
}
#endif

#endif /* PINNACLE_MODEL_H */
