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
import CMarvinCore

/// The analog panel's "Additional options" row: the gear opens the video standard and the decoder's
/// further options in a popover. Port of the Windows flyout (DecoderOptionsView.xaml).
struct DecoderOptionsRow: View {
    let model: WindowModel
    @State private var shown = false

    var body: some View {
        HStack {
            Text("Additional options")
            Spacer()
            Button { shown = true } label: {
                Image(systemName: "gearshape").frame(width: 18)
            }
            .help("Decoder, video standard and decoder options")
            .accessibilityLabel("Additional options")
            .accessibilityHint("Hardware or software decoder, video standard, and the decoder's options")
            .popover(isPresented: $shown, arrowEdge: .trailing) {
                DecoderOptionsView(model: model)
            }
        }
    }
}

/// The popover: the decoder choice (hardware / software) with its note, the video standard (locked while
/// capturing), then the chosen decoder's options in groups (live, like the sliders; the core's list,
/// marvin_decoder_option_list), each shown as the core says (marvin_control_kind) with the core's labels, value
/// texts, group headers and help.
struct DecoderOptionsView: View {
    let model: WindowModel

    /// The options split where a group header starts.
    private var groups: [(header: String, options: [ControlSliderModel])] {
        var out: [(header: String, options: [ControlSliderModel])] = []
        for o in model.decoderOptions {
            let header = model.decoderGroupHeader(o)
            if !header.isEmpty || out.isEmpty { out.append((header, [])) }
            out[out.count - 1].options.append(o)
        }
        return out
    }

    var body: some View {
        @Bindable var m = model
        @Bindable var decoder = model.decoderChoice
        Form {
            // hardware or software decoder (araw), where the core offers araw; the options below are
            // that decoder's
            if Marvin.captureImageAvailable(MARVIN_CAPTURE_IMAGE_ARAW) {
            Section {
                Picker(decoder.label, selection: $decoder.value) {
                    // the software decoder is greyed out while a standard it does not do is chosen
                    ForEach(decoder.choices.indices, id: \.self) { i in
                        let item = Marvin.decoderItem(decoder.min + i, std: model.selectedStandard?.std ?? MARVIN_STD_AUTO)
                        Text(item.text).tag(decoder.min + i).selectionDisabled(!item.ok)
                    }
                }
                .disabled(!decoder.isEnabled)
                .help(decoder.help)
                Text(LocalizedStringKey(String(cString: marvin_control_note(MARVIN_CTL_DECODER))))  // _italic_
                    .font(.caption)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
                if !decoder.isEnabled {
                    // greyed out while a capture runs: say so
                    Text(String(cString: marvin_control_disabled_text(MARVIN_CTL_DECODER)))
                        .font(.caption)
                        .foregroundStyle(.orange)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }
            }
            Section {
                Picker("Video standard", selection: $m.selectedStandard) {
                    ForEach(model.standards) { s in
                        let item = Marvin.stdItem(s.std, software: model.softwareDecoder)
                        Text(item.text).tag(Optional(s)).selectionDisabled(!item.ok)
                    }
                }
                .disabled(!model.isIdle)
                .help("Auto finds PAL, NTSC, NTSC 4.43 or PAL-60 from the signal")
            }
            ForEach(groups, id: \.header) { group in
                Section(group.header) {
                    ForEach(group.options) { DecoderOptionRow(option: $0) }
                }
            }
            Section {
                HStack {
                    Spacer()
                    Button("Reset to Defaults") { model.resetDecoderOptions() }
                        .help("Sets every option here back to its default; the video standard stays")
                }
            }
        }
        .formStyle(.grouped)
        .frame(width: 380, height: 640)
    }
}

/// One decoder option: a switch, a pop-up menu or a slider row.
private struct DecoderOptionRow: View {
    @Bindable var option: ControlSliderModel
    /// The core's note under the option (marvin_control_note), "" for most.
    private var note: String { String(cString: marvin_control_note(option.control)) }

    var body: some View {
        Group {
            if option.kind == MARVIN_CTL_KIND_TOGGLE {
                Toggle(option.label, isOn: $option.isOn)
                    .toggleStyle(.switch)
                    .disabled(!option.isEnabled)
            } else if option.kind == MARVIN_CTL_KIND_CHOICE {
                Picker(option.label, selection: $option.value) {
                    ForEach(Array(option.choices.enumerated()), id: \.offset) { i, name in
                        Text(name).tag(option.min + i)
                    }
                }
                .disabled(!option.isEnabled)
            } else {
                SliderRow(slider: option)
            }
            if !note.isEmpty {
                Text(note)
                    .font(.caption)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
        .help(option.toolTip)
    }
}
