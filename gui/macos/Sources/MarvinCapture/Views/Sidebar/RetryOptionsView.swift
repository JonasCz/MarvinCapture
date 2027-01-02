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

import SwiftUI

/// The gear of "DV error repair" / "HDV error repair": opens its settings in a popover.
struct RetryOptionsButton: View {
    let kind: KindSettingsModel
    let accessibilityName: String
    @State private var shown = false

    var body: some View {
        Button { shown = true } label: {
            Image(systemName: "gearshape").frame(width: 18)
        }
        .help("Error repair settings")
        .accessibilityLabel(accessibilityName)
        .accessibilityHint("How errors are repaired: retries, slow play")
        .popover(isPresented: $shown, arrowEdge: .trailing) {
            RetryOptionsView(kind: kind, options: kind.retryOptions)
        }
    }
}

/// The error repair settings of a tab, in the gear's popover: the mode, what it does, and the settings that
/// belong to it. Modes, speeds, texts, ranges and what is allowed come from the core. Locked while
/// capturing. Port of RetryOptionsView.xaml.
struct RetryOptionsView: View {
    @Bindable var kind: KindSettingsModel
    @Bindable var options: RetryOptionsModel

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            Field("\(kind.repairLabel) mode") {
                Picker("\(kind.repairLabel) mode", selection: $kind.repairModeIndex) {
                    ForEach(kind.repairModes, id: \.self) { m in
                        Text(Marvin.repairModeLabel(m)).tag(m).selectionDisabled(!kind.repairModeAllowed(m))
                    }
                }
                .labelsHidden()
                .disabled(kind.repairModes.count < 2)
            }
            if !kind.repairNote.isEmpty { note(kind.repairNote, color: .orange) }
            note(kind.repairText)
            if kind.repairRetries {
                Field("Attempts per section") {
                    Picker("Attempts per section", selection: $options.attemptsIndex) {
                        ForEach(0..<Marvin.retryAttemptsCount, id: \.self) { i in Text(Marvin.retryAttemptsLabel(i)).tag(i) }
                    }
                    .labelsHidden()
                    .help(options.attemptsHelp)
                }
                NumberField(title: "Ignore errors at start/end/scene changes (sec)", value: $options.ignoreStartSeconds,
                            range: options.ignoreStartRange, help: options.ignoreStartHelp, width: 52)
            }
            if kind.repairSlow {
                Field("Speed to use for slow play") {
                    Picker("Speed to use for slow play", selection: $kind.slowSpeedIndex) {
                        ForEach(0..<Marvin.slowSpeedCount, id: \.self) { i in
                            Text(kind.slowSpeedLabels[i]).tag(i).selectionDisabled(!kind.slowSpeedAllowed(i))
                        }
                    }
                    .labelsHidden()
                }
                note(kind.slowSpeedText)
            }
        }
        .disabled(!options.isEditable)
        .padding(16)
        .frame(width: 320)
    }

    private func note(_ text: String, color: Color = .secondary) -> some View {
        Text(text).font(.caption).foregroundStyle(color).fixedSize(horizontal: false, vertical: true)
    }
}
