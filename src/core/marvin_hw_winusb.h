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

#ifndef MARVIN_HW_WINUSB_H
#define MARVIN_HW_WINUSB_H

#include <stddef.h>
#include <stdint.h>

#include "marvin_hw_device.h"

/* A transfer timeout kept by the WinUSB driver itself on the given (OUT) endpoints.
 *
 * libusb sets PIPE_TRANSFER_TIMEOUT to 0 (none) on every pipe and times transfers out in the
 * process (CancelIoEx when its timer runs out). When the process is killed (TerminateProcess)
 * while the Render design streams, its queued bulk OUT transfers are not cancelled and the
 * device does not take them: they stay pending in the driver, the process never finishes
 * exiting and the device stays open ("in use") until it is unplugged. With the pipe timeout
 * the driver ends them after ms however the process ended (700-USB, AMD xHCI, Windows 10:
 * the device opens again ~3.1 s after the kill with 3000 ms). A pending IN read on the same
 * controller is cancelled at the kill, so the capture pipes do not need it.
 *
 * libusb does not expose its WinUSB handle. It is found in libusb's per-handle data, where the
 * Windows backend keeps interface 0's file handle and, next to it, its WinUSB interface handle
 * (marvin_hw_find_handle_pair), and taken only if winusb.dll's record behind the interface handle
 * names that file and the device descriptor is the unit's. Nothing is sent to the device to
 * find it. (A second interface handle of our own is no way round it: WinUsb_Initialize selects
 * alternate setting 0 on the device.) libusb resets the policies on every alternate setting
 * change: call after the last one.
 *
 * Returns the number of endpoints set, 0 if none could be (logged), -1 off Windows. */
int marvin_hw_winusb_pipe_timeout(marvin_hw_device_t *dev, const uint8_t *eps, int n_eps, unsigned ms);

/* The offset of the first pointer-aligned slot in mem[0..len) that holds a Windows handle
 * value (non-zero, a multiple of 4, below 2^24) followed by a slot accept() takes with it, or
 * -1. Hardware-free part of marvin_hw_winusb_pipe_timeout(), exposed for the test. */
long marvin_hw_find_handle_pair(const void *mem, size_t len,
                                int (*accept)(uintptr_t handle, uintptr_t next, void *user), void *user);

#endif
