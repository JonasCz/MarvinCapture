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

import Foundation
import Observation
import CMarvinCore

/// One analog control, sourced from marvin_get_control: a proc-amp slider (brightness ... audio gain) or
/// one of the decoder's further options, shown as a slider, a toggle or a choice (marvin_control_kind).
/// Port of ControlSliderViewModel.
@MainActor @Observable
final class ControlSliderModel: Identifiable {
    let control: marvin_control_t
    nonisolated var id: UInt32 { control.rawValue }
    let kind: marvin_control_kind_t
    /// The core's help text, for the tooltip ("" for none).
    private(set) var help: String
    /// What is measured right now (marvin_control_live_text), "" for none.
    var liveText = ""
    var toolTip: String { liveText.isEmpty ? help : help + "\n\n" + liveText }
    /// A decoder option starts a new group in the Additional options popover: its header, else "".
    let groupHeader: String
    /// A choice's items, min...max (marvin_format_control_value).
    private(set) var choices: [String] = []

    var label = ""
    var min = 0
    var max = 0
    var step = 1
    var def = 0
    var isEnabled = true
    /// Audio gain is dB * 10 in the API and shown with one decimal.
    var isDb = false

    var value = 0 {
        didSet {
            if !suppressChange { onChanged(control, value) }
        }
    }

    @ObservationIgnored private var suppressChange = false
    @ObservationIgnored private let onChanged: (marvin_control_t, Int) -> Void

    init(_ control: marvin_control_t, isDb: Bool = false, groupHeader: String = "",
         onChanged: @escaping (marvin_control_t, Int) -> Void) {
        self.control = control
        self.isDb = isDb
        self.groupHeader = groupHeader
        self.onChanged = onChanged
        kind = Marvin.controlKind(control)
        help = Marvin.controlHelp(control, software: false)
        // label, range and default before a device reports its own (no device yet)
        if let info = Marvin.controlDefaults(control) { load(from: info) }
    }

    /// Audio gain is dB * 10, shown with one decimal; the decoder options' texts are the core's.
    var valueText: String {
        if control.rawValue >= MARVIN_CTL_VIDEO_AGC.rawValue { return Marvin.controlValueText(control, value) }
        return isDb ? String(format: "%.1f dB", Double(value) / 10.0) : String(value)
    }

    /// A toggle's state.
    var isOn: Bool {
        get { value != 0 }
        set { value = newValue ? 1 : 0 }
    }
    var resetName: String { "Reset \(label) to default" }

    /// Slider.value is a Double; this adapts it to the integer API value.
    var sliderValue: Double {
        get { Double(value) }
        set { value = Int(newValue.rounded()) }
    }

    /// Takes what the core reports (range, current value, enabled) without echoing it back.
    func load(from info: marvin_control_info_t) {
        suppressChange = true
        label = cString(info.label)
        min = Int(info.min)
        max = Int(info.max)
        if kind == MARVIN_CTL_KIND_CHOICE && choices.count != max - min + 1 {
            choices = (min...Swift.max(min, max)).map { Marvin.controlValueText(control, $0) }
        }
        step = info.step <= 0 ? 1 : Int(info.step)
        def = Int(info.def)
        value = Int(info.value)
        isEnabled = info.enabled != 0
        suppressChange = false
    }

    /// The label and help for the decoder chosen (some controls are in both lists).
    func setDecoder(software: Bool) {
        label = Marvin.controlLabel(control, software: software)
        help = Marvin.controlHelp(control, software: software)
    }

    func resetToDefault() { value = def }
}
