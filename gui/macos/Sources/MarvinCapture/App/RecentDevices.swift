// Pinnacle Studio 500-USB open driver
// Copyright (C) 2026 Jonas Cz.
//
// This program is free software: you can redistribute it and/or modify it
// under the terms of the GNU Affero General Public License as published by
// the Free Software Foundation, either version 3 of the License, or (at your
// option) any later version.
//
// This program is distributed in the hope that it will be useful, but WITHOUT
// ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
// FITNESS FOR A PARTICULAR PURPOSE. See the GNU Affero General Public License
// for more details.
//
// You should have received a copy of the GNU Affero General Public License
// along with this program. If not, see <https://www.gnu.org/licenses/>.

import AppKit
import CMarvinCore

/// A "Recent devices" entry of the Dock menu: the window that has the device comes forward, else a
/// new window opens on it (`--device`).
@MainActor
enum RecentDevices {
    /// Posted to the process that holds a device; the object is its pid as text.
    private static let comeForward = Notification.Name("MarvinCapture.comeForward")

    /// Every instance listens for another one asking it to come forward.
    static func listen(_ action: @escaping @MainActor () -> Void) {
        DistributedNotificationCenter.default().addObserver(
            forName: comeForward, object: String(ProcessInfo.processInfo.processIdentifier), queue: .main) { _ in
            MainActor.assumeIsolated { action() }
        }
    }

    static func open(_ value: String, model: WindowModel?, bringOwnForward: () -> Void) {
        // The device list's entry for the value: a serial, or a port id stored before it was known.
        let info = model?.deviceInfos.first {
            $0.idString == value || Marvin.deviceRememberValue($0).caseInsensitiveCompare(value) == .orderedSame
        }
        if let info {
            if info.idString == model?.openedDeviceID {
                bringOwnForward()
                return
            }
            if info.state == MARVIN_DEV_IN_USE || info.state == MARVIN_DEV_PREPARING,
               info.owner_pid != 0,
               let other = NSRunningApplication(processIdentifier: pid_t(info.owner_pid)),
               other.bundleIdentifier != nil, other.bundleIdentifier == Bundle.main.bundleIdentifier {
                NSApp.yieldActivation(to: other)
                DistributedNotificationCenter.default().postNotificationName(
                    comeForward, object: String(info.owner_pid), userInfo: nil, deliverImmediately: true)
                other.activate()
                return
            }
        }
        // Not connected, free, or held by a program without a window: the new window says so.
        NewWindow.open(arguments: ["--device", value]) { error in
            if let error { model?.showInfo("Could not open a new window", error, .error) }
        }
    }
}
