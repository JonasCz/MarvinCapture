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

/// The gear next to "Retry bad sections": opens the retry settings in a popover.
struct RetryOptionsButton: View {
    let options: RetryOptionsModel
    let accessibilityName: String
    @State private var shown = false

    var body: some View {
        Button { shown = true } label: {
            Image(systemName: "gearshape").frame(width: 18)
        }
        .help("Retry settings")
        .accessibilityLabel(accessibilityName)
        .accessibilityHint("Attempts per section and the ignored start")
        .popover(isPresented: $shown, arrowEdge: .bottom) {
            RetryOptionsView(options: options)
        }
    }
}

/// The retry of bad sections, in the gear's popover: attempts and the ignored start. Shared by the DV and HDV
/// tabs; ranges and help texts from the core. Locked while capturing. Port of RetryOptionsView.xaml.
struct RetryOptionsView: View {
    @Bindable var options: RetryOptionsModel

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            NumberField(title: "Attempts per section", value: $options.attempts, range: options.attemptsRange,
                        help: options.attemptsHelp, width: 52)
            NumberField(title: "Ignore damage at start/end/scene changes (seconds, 0 = off)", value: $options.ignoreStartSeconds,
                        range: options.ignoreStartRange, help: options.ignoreStartHelp, width: 52)
        }
        .disabled(!options.isEditable)
        .padding(16)
        .frame(width: 320)
    }
}
