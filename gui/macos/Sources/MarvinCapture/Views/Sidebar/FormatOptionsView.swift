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

/// The display aspect ratio choice shown at the top of a format's settings (marvin_aspect_t order:
/// Auto, 4:3, 16:9); only for a format that stores one.
struct AspectOption {
    var selection: Binding<Int>
    let enabled: Bool
    let help: String
    let accessibilityName: String
}

/// The gear right of a format picker: opens the format's settings (display aspect ratio, deinterlace,
/// quality) in a popover; disabled when the selected format has none (raw DV, HDV, ...). The caller
/// disables it while capturing.
struct FormatOptionsButton: View {
    let options: FormatOptionsModel
    let aspect: AspectOption
    let accessibilityName: String
    @State private var shown = false

    var body: some View {
        Button { shown = true } label: {
            Image(systemName: "gearshape").frame(width: 18)
        }
        .disabled(!options.options.hasAny && !aspect.enabled)
        .help("Format settings")
        .accessibilityLabel(accessibilityName)
        .accessibilityHint("Display aspect ratio, audio, timecode, deinterlacing or quality of the selected format, where it has any")
        .popover(isPresented: $shown, arrowEdge: .trailing) {
            FormatOptionsView(options: options, aspect: aspect)
        }
    }
}

/// The settings of one output format, in the gear's popover. Built from the core's marvin_format_options() for
/// the selected format: only the parts whose has_* flag is set, with the core's labels, range and help texts.
/// Locked while capturing. Port of FormatOptionsView.xaml.
struct FormatOptionsView: View {
    @Bindable var options: FormatOptionsModel
    let aspect: AspectOption

    var body: some View {
        let o = options.options
        VStack(alignment: .leading, spacing: 14) {
            if aspect.enabled {
                Field("Display aspect ratio") {
                    VStack(alignment: .leading, spacing: 8) {
                        AspectPicker(selection: aspect.selection, label: aspect.accessibilityName, help: aspect.help)
                            .pickerStyle(.segmented)
                        Text(aspect.help).font(.caption).foregroundStyle(.secondary)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                }
            }

            if o.hasPcmAudio {
                VStack(alignment: .leading, spacing: 4) {
                    Toggle(o.pcmAudioLabel, isOn: $options.pcmAudio).toggleStyle(.checkbox)
                    Text(o.pcmAudioHelp).font(.caption).foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }

            if o.hasTimecodeTrack {
                VStack(alignment: .leading, spacing: 4) {
                    Toggle(o.timecodeTrackLabel, isOn: $options.timecodeTrack).toggleStyle(.checkbox)
                    Text(o.timecodeTrackHelp).font(.caption).foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }

            // (without a warning the note is under the picker)
            if !o.note.isEmpty && !options.warning.isEmpty {
                Text(o.note).font(.caption).foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }

            if o.hasDeinterlace {
                // two choices in marvin_deinterlace_t order
                Field(o.deinterlaceLabel) {
                    VStack(alignment: .leading, spacing: 8) {
                        Picker(o.deinterlaceLabel, selection: $options.deinterlace) {
                            Text(o.keepFieldsLabel).tag(Int(MARVIN_DEINTERLACE_KEEP_FIELDS.rawValue))
                            Text(o.doubleRateLabel).tag(Int(MARVIN_DEINTERLACE_DOUBLE_RATE.rawValue))
                        }
                        .pickerStyle(.radioGroup)
                        .labelsHidden()
                        .accessibilityLabel(o.deinterlaceLabel)
                        if options.keepFieldsChosen {
                            InfoBannerContent(severity: .warning, title: "", message: o.keepFieldsHelp)
                        } else {
                            Text(o.doubleRateHelp).font(.caption).foregroundStyle(.secondary)
                                .fixedSize(horizontal: false, vertical: true)
                        }
                    }
                }
            }

            if o.hasQuality {
                // lower is better; the data-rate line follows the slider
                let lo = Double(o.qualityMin)
                let hi = Swift.max(Double(o.qualityMax), lo + 1)
                let value = Binding<Double>(
                    get: { Double(options.quality) },
                    set: { options.quality = Int($0.rounded()) })
                VStack(alignment: .leading, spacing: 4) {
                    HStack {
                        Text(o.qualityLabel)
                        Spacer()
                        Text(String(options.quality)).font(.caption).monospacedDigit().foregroundStyle(.secondary)
                    }
                    Slider(value: value, in: lo...hi)   // no `step:`: it would draw a tick per step
                        .accessibilityLabel(o.qualityLabel)
                        .accessibilityValue(String(options.quality))
                    HStack {
                        Text(o.qualityLowLabel)
                        Spacer()
                        Text(o.qualityHighLabel)
                    }
                    .font(.caption).foregroundStyle(.tertiary)
                    Text(options.qualityHint).padding(.top, 4)
                    Text(o.qualityHelp).font(.caption).foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }

        }
        .padding(16)
        .frame(width: 340, alignment: .leading)
        .disabled(!options.isEditable)
    }
}
