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

/// The right-hand pane: a frame of the picture's aspect, as large as fits, centred; the window
/// background around it is the letterbox. Port of UpdatePreviewFrame / TrackPreviewAspect (the model
/// tracks the aspect, `Pin.fitRect` is the core's own fit rule).
struct PreviewArea: View {
    let model: WindowModel

    var body: some View {
        GeometryReader { geo in
            let dar = model.previewDar
            let fit = Pin.fitRect(darNum: dar.num, darDen: dar.den,
                                  width: Int(geo.size.width), height: Int(geo.size.height))
            ZStack {
                ZStack {
                    PreviewView(model: model)
                    if !model.previewHasVideo { NoVideoCard(model: model) }
                    else if !model.previewCaption.isEmpty { PreviewCaption(model: model) }
                }
                .frame(width: CGFloat(Swift.max(1, fit.width)), height: CGFloat(Swift.max(1, fit.height)))
            }
            .frame(width: geo.size.width, height: geo.size.height)
        }
        .padding(MainView.padding)
    }
}

/// No signal over a live picture: without one the analog decoder free-runs and keeps sending (dark,
/// noisy) frames, so the card is hidden. A small floating version of it, light in both appearances (it
/// sits on a dark picture). The line is the core's (after 1 s without a signal), the countdown the card's.
struct PreviewCaption: View {
    let model: WindowModel

    var body: some View {
        VStack(spacing: 8) {
            MarvinIdleView(size: CGSize(width: 72, height: 60))   // animated only while this box shows
            Text(model.previewCaption)
                .multilineTextAlignment(.center)
                .frame(maxWidth: 360)
            if model.noSignalCountdownVisible {
                VStack(spacing: 6) {
                    Text(model.noSignalCountdownText).fontWeight(.semibold)
                    ProgressView(value: model.noSignalCountdownFraction, total: 1)
                        .progressViewStyle(.linear)
                        .frame(width: 240)
                        .accessibilityLabel(model.noSignalCountdownText)
                }
            }
        }
        .foregroundStyle(.black)
        .environment(\.colorScheme, .light)
        .padding(.horizontal, 20)
        .padding(.top, 14)
        .padding(.bottom, 16)
        .background(Color(white: 0.976).opacity(0.88), in: RoundedRectangle(cornerRadius: 8))
        .overlay(RoundedRectangle(cornerRadius: 8).strokeBorder(Color.black.opacity(0.14)))
        .padding(16)
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .bottom)
    }
}

/// Why there is no picture: the core's sentence, the preparing progress, the no-signal countdown.
struct NoVideoCard: View {
    let model: WindowModel

    var body: some View {
        VStack(spacing: 12) {
            MarvinIdleView()   // animated only while this card shows
            Text(model.noVideoText)
                .multilineTextAlignment(.center)
                .foregroundStyle(.secondary)
                .frame(maxWidth: 280)   // same as Windows: a compact card
                .textSelection(.enabled)
            if model.progressVisible {
                Group {
                    if model.progressIndeterminate { ProgressView().progressViewStyle(.linear) }
                    else { ProgressView(value: model.progressValue, total: 100).progressViewStyle(.linear) }
                }
                .frame(width: 240)
                .accessibilityLabel("Preparing the device")
            }
            if model.noSignalCountdownVisible {
                VStack(spacing: 6) {
                    Text(model.noSignalCountdownText).fontWeight(.semibold)
                    ProgressView(value: model.noSignalCountdownFraction, total: 1)
                        .progressViewStyle(.linear)
                        .frame(width: 240)
                        .accessibilityLabel(model.noSignalCountdownText)
                }
            }
        }
        .padding(16)
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .background(Color(nsColor: .controlBackgroundColor))
        .overlay(Rectangle().strokeBorder(.separator))
    }
}
