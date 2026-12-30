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
import SwiftUI

/// Device picker and the input selector.
struct SourceCard: View {
    let app: AppModel
    private var model: WindowModel { app.window }

    var body: some View {
        @Bindable var m = app.window
        Card {
            DevicePopUp(
                devices: model.devices,
                selection: model.selectedDeviceID,
                enabled: model.deviceSelectEnabled,
                placeholder: model.noDevices ? "No devices found" : "Select a device",
                onSelect: { model.selectedDeviceID = $0 })
                .disabled(!model.deviceSelectEnabled)   // SwiftUI re-applies its environment state to the control
                .frame(maxWidth: .infinity)
            // The device itself is in the pop-up; only the USB-hub warning is worth a line of its own.
            if let d = model.selectedDevice, d.isBehindHub { HubWarning(device: d) }
            // An input the core cannot bring up (marvin_input_available) is a disabled segment with the
            // core's reason as its tooltip and as the caption below.
            InputSegments(
                labels: ["DV / HDV", "S-Video", "Composite"],
                tips: ["DV / HDV: FireWire camera or deck, DV and HDV are detected automatically",
                       model.inputUnavailableText[1] ?? "S-Video", model.inputUnavailableText[2] ?? "Composite"],
                enabled: (0..<3).map { model.isInputAvailable($0) },
                selection: model.inputIndex,
                onSelect: { m.inputIndex = $0 })
                .disabled(!model.isIdle)
            if let hint = model.analogUnavailableHint {
                Text(hint)
                    .font(.caption).foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
    }
}

/// The hub warning of the selected device (the closed popup only has room for the name).
private struct HubWarning: View {
    let device: DeviceItem

    var body: some View {
        Text(device.hubLine)
            .font(.caption).foregroundStyle(.orange)
            .lineLimit(1)
            .truncationMode(.middle)
            .help(device.hubHint ?? "")
            .accessibilityLabel(device.accessibilityName)
    }
}

/// The input selector as a real segmented control: SwiftUI's segmented Picker cannot disable one
/// segment or give it its own tooltip, NSSegmentedControl can.
private struct InputSegments: NSViewRepresentable {
    let labels: [String]
    let tips: [String]
    let enabled: [Bool]
    let selection: Int
    let onSelect: (Int) -> Void

    func makeCoordinator() -> Coordinator { Coordinator() }

    func makeNSView(context: Context) -> NSSegmentedControl {
        let c = NSSegmentedControl(labels: labels, trackingMode: .selectOne,
                                   target: context.coordinator, action: #selector(Coordinator.changed(_:)))
        c.segmentDistribution = .fillEqually
        c.setContentHuggingPriority(.defaultLow, for: .horizontal)
        c.setAccessibilityLabel("Input")
        return c
    }

    func sizeThatFits(_ proposal: ProposedViewSize, nsView: NSSegmentedControl, context: Context) -> CGSize? {
        CGSize(width: proposal.width ?? nsView.intrinsicContentSize.width, height: nsView.intrinsicContentSize.height)
    }

    func updateNSView(_ c: NSSegmentedControl, context: Context) {
        context.coordinator.onSelect = onSelect
        c.isEnabled = context.environment.isEnabled
        for i in 0..<c.segmentCount {
            c.setEnabled(i < enabled.count ? enabled[i] : true, forSegment: i)
            c.setToolTip(i < tips.count ? tips[i] : nil, forSegment: i)
        }
        if c.selectedSegment != selection { c.selectedSegment = selection }
    }

    @MainActor final class Coordinator: NSObject {
        var onSelect: (Int) -> Void = { _ in }
        @objc func changed(_ sender: NSSegmentedControl) { onSelect(sender.selectedSegment) }
    }
}
