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

/// The gear of "DV/HDV error repair...": opens its settings in a popover.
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
        .accessibilityHint("Retry of errors, and playing the tape in slow motion")
        .popover(isPresented: $shown, arrowEdge: .bottom) {
            RetryOptionsView(kind: kind, options: kind.retryOptions)
        }
    }
}

/// DV/HDV error repair, in the gear's popover: the retry of bad sections (the toggle per tab, its numbers
/// shared by both), and playing a DV tape in slow motion. Texts, ranges and what is allowed come from the
/// core. Locked while capturing. Port of RetryOptionsView.xaml.
struct RetryOptionsView: View {
    @Bindable var kind: KindSettingsModel
    @Bindable var options: RetryOptionsModel

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            Toggle("Retry errors", isOn: $kind.retry)
                .help(kind.retryHelp)
                .disabled(!kind.retryEnabled)
            note(kind.retryText)
            Group {
                NumberField(title: "Attempts per section", value: $options.attempts, range: options.attemptsRange,
                            help: options.attemptsHelp, width: 52)
                NumberField(title: "Ignore damage at start/end/scene changes (seconds)", value: $options.ignoreStartSeconds,
                            range: options.ignoreStartRange, help: options.ignoreStartHelp, width: 52)
            }
            .disabled(!kind.retry)
            Divider().padding(.vertical, 4)
            Toggle("Play tape in slow motion", isOn: $kind.slowPlayChecked)
                .disabled(!kind.slowPlayEnabled)
            note(kind.slowPlayText)
            note(kind.slowPlayNote, color: .orange)
        }
        .disabled(!options.isEditable)
        .padding(16)
        .frame(width: 320)
    }

    private func note(_ text: String, color: Color = .secondary) -> some View {
        Text(text).font(.caption).foregroundStyle(color).fixedSize(horizontal: false, vertical: true)
    }
}
