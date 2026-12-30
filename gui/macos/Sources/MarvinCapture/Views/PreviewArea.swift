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
/// tracks the aspect, `Marvin.fitRect` is the core's own fit rule).
struct PreviewArea: View {
    let model: WindowModel

    var body: some View {
        GeometryReader { geo in
            let dar = model.previewDar
            let fit = Marvin.fitRect(darNum: dar.num, darDen: dar.den,
                                     width: Int(geo.size.width), height: Int(geo.size.height))
            ZStack {
                ZStack {
                    PreviewView(model: model)
                    // no picture (no device, preparing, no signal, a new device's first frames): the window
                    // background, never the last frame of whatever showed before
                    if !model.previewHasVideo { Color(nsColor: .windowBackgroundColor) }
                    if model.previewBoxVisible { PreviewMessageBox(model: model) }
                }
                .frame(width: CGFloat(Swift.max(1, fit.width)), height: CGFloat(Swift.max(1, fit.height)))
            }
            .frame(width: geo.size.width, height: geo.size.height)
        }
        .padding(MainView.padding)
    }
}

/// The one message box, over the window background (no picture) or floating over a live picture (the
/// analog decoder free-runs without a signal and sends dark frames): Marvin, why there is no picture, the
/// preparing progress, the no-signal countdown. Whether it shows and its text are the core's
/// (marvin_preview_message: it stays up through a device or input switch, and over a picture comes only after
/// 1 s without a signal). Its background is the window's, so without a picture it blends in, borderless.
struct PreviewMessageBox: View {
    let model: WindowModel

    var body: some View {
        // One fixed size whatever it says, so it does not jump as the text changes: the text area below
        // Marvin holds three lines (the longest texts take two at this width), or two and the countdown,
        // centred in it. Only the last capture's counts below it make the box taller.
        VStack(spacing: 6) {
            MarvinIdleView(size: CGSize(width: 108, height: 90))   // animated only while this box shows
            VStack(spacing: 8) {
                // centred on one line, left-aligned when it wraps
                ViewThatFits(in: .horizontal) {
                    Text(model.noVideoText)
                        .multilineTextAlignment(.center)
                        .fixedSize(horizontal: true, vertical: false)
                    Text(model.noVideoText)
                        .multilineTextAlignment(.leading)
                        .lineLimit(3)
                        .frame(maxWidth: .infinity, alignment: .leading)
                }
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
            .frame(width: 360, height: 80)   // the text area: its content centred
            if !model.captureInfoText.isEmpty, !model.savedFileText.isEmpty {
                // left-aligned, like the counts below
                VStack(alignment: .leading, spacing: 10) {
                    Text(model.savedFileText)
                        .lineLimit(1).truncationMode(.middle)
                        .help(model.savedFilePath)
                    Button("Show in Finder") { WindowModel.showInFinder(model.savedFilePath) }
                }
                .frame(width: 360, alignment: .leading)
            }
            if !model.captureInfoText.isEmpty {
                Divider().frame(width: 360).padding(.top, 14).padding(.bottom, 8)
                // scrolls when the preview is too low for it
                ViewThatFits(in: .vertical) {
                    captureInfo
                    ScrollView { captureInfo }
                }
                .frame(width: 360)
            }
        }
        .padding(.horizontal, 20)
        .padding(.top, 14)
        .padding(.bottom, 16)
        .background(Color(nsColor: .windowBackgroundColor), in: RoundedRectangle(cornerRadius: 8))
        .overlay(RoundedRectangle(cornerRadius: 8).strokeBorder(.separator).opacity(model.previewHasVideo ? 1 : 0))
        .padding(16)
        .frame(maxWidth: .infinity, maxHeight: .infinity)   // centred in the preview
    }

    /// After a capture, until video comes in again: its counts (marvin_preview_capture_info).
    private var captureInfo: some View {
        Text(model.captureInfoText)
            .font(.caption)
            .foregroundStyle(.secondary)
            .textSelection(.enabled)
            .fixedSize(horizontal: false, vertical: true)
            .frame(maxWidth: .infinity, alignment: .leading)
    }
}
