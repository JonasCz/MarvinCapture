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

/// The per-kind (DV, HDV) file options: format (its settings behind the gear: `formatOptions`), scene
/// split, no-signal timeout, time limit, error repair (toggle; mode, retry settings and slow play speed
/// behind the gear, each tab its own), aspect. Port of KindSettingsViewModel.
@MainActor @Observable
final class KindSettingsModel: Identifiable {
    enum Field { case format, split, idle, duration, repair, aspect }

    let kind: marvin_kind_t
    let tabHeader: String
    /// Empty until the encoder probe is done (`refreshFormats`): marvin_formats() would run it on the main thread.
    private(set) var formats: [FormatItem] = []
    /// The selected format's settings (deinterlace, quality, ...), behind the gear next to the picker.
    let formatOptions: FormatOptionsModel
    /// A saved or command-line format the list may not have yet: the H.264 / HEVC entries only appear
    /// once the encoder probe is done.
    @ObservationIgnored private var wantedFormat: marvin_format_t?
    nonisolated var id: UInt32 { kind.rawValue }

    /// Called after any option changed (the window model saves it and updates the preview / hint).
    @ObservationIgnored var onChanged: ((KindSettingsModel, Field) -> Void)?

    var selectedFormat: FormatItem? = nil {
        didSet {
            formatOptions.format = selectedFormat?.format
            onChanged?(self, .format)
        }
    }
    var splitIntoScenes = true { didSet { onChanged?(self, .split) } }
    /// Stop after this long without signal (minutes); 0 = never.
    var idleStopMinutes = 5 { didSet { onChanged?(self, .idle) } }
    /// Stop after this long of capture time (minutes), signal or not; 0 = never.
    var maxDurationMinutes = 0 { didSet { onChanged?(self, .duration) } }
    /// "DV error repair" / "HDV error repair": what `repairMode` says is on.
    var repairOn = false { didSet { onChanged?(self, .repair) } }
    /// The mode the user chose (marvin_repair_mode_t), kept while the deck cannot; `repairModeIndex` applies.
    var repairMode = 0 { didSet { onChanged?(self, .repair) } }
    /// The speed for slow play the user chose (`Marvin.slowSpeedValue`; 0 = Auto), kept while the deck does not have it.
    var slowSpeed = 0 { didSet { onChanged?(self, .repair) } }
    /// The status' deck_slow_play: 1 the deck has it, 0 not, -1 not known.
    var deckSlowPlay: Int32 = -1
    /// The status' deck_speed_missing: the playback speeds the deck does not have.
    var deckSpeedMissing: UInt32 = 0
    /// The items of "Speed to use for slow play", with the deck's speeds as far as they are known.
    var slowSpeedLabels: [String] = (0..<Marvin.slowSpeedCount).map { Marvin.slowSpeedLabel($0) }
    /// How the retry works (attempts, ignored damage): this tab's own.
    let retryOptions = RetryOptionsModel()
    /// Aspect override (marvin_aspect_t order: Auto, 4:3, 16:9): the user's choice, kept (and saved) while the
    /// picker is disabled, so it comes back with a format that stores an aspect.
    var aspectIndex = 0 { didSet { onChanged?(self, .aspect) } }

    init(kind: marvin_kind_t, tabHeader: String, choices: FormatChoices) {
        self.kind = kind
        self.tabHeader = tabHeader
        formatOptions = FormatOptionsModel(choices: choices, analog: false)   // DV and HDV share the DV choices
    }

    /// (Re)fills the format list (after the encoder probe), keeping the selection or the wanted format if
    /// the list has it, else the kind's default.
    func refreshFormats() {
        let keep = selectedFormat?.format ?? wantedFormat
        formats = FormatItem.formats(for: kind)
        selectedFormat = formats.first { $0.format == keep } ?? formats.first(where: \.isDefault) ?? formats.first
    }

    /// The aspect picker is enabled only for a format that stores an aspect (not raw .dv / .m2t).
    var aspectEnabled: Bool { selectedFormat?.supportsAspect ?? false }
    /// The aspect (marvin_aspect_t index) this kind's files and its preview use: the choice, or Auto while the
    /// picker is disabled (a disabled control never has an effect).
    var effectiveAspectIndex: Int { aspectEnabled ? aspectIndex : 0 }
    /// The aspect picker's tooltip, from the core: what it does for the selected format, or why it is disabled.
    var aspectHelp: String { selectedFormat.map { Marvin.formatAspectHelp($0.format) } ?? "" }
    /// The selected format always splits into scenes (the core's marvin_format_info_t.scene_split_forced).
    var splitForced: Bool { selectedFormat?.sceneSplitForced ?? false }
    /// What the toggle shows: on while the format forces it, else the user's choice (kept and saved meanwhile).
    var splitChecked: Bool {
        get { splitForced || splitIntoScenes }
        set { if !splitForced { splitIntoScenes = newValue } }
    }
    /// The toggle is enabled for a format with scene split that does not force it.
    var splitEnabled: Bool { (selectedFormat?.supportsSceneSplit ?? false) && !splitForced }
    /// The format picker's tooltip, from the core (AVI / MOV need a clean finish; HDV: MOV / MKV are not truly lossless); "" for none.
    var formatHelp: String { Marvin.formatKindHelp(kind) }
    /// The toggle's tooltip, from the core: what it does, or why it is always on.
    var splitHelp: String { selectedFormat.map { Marvin.formatSceneSplitHelp($0.format) } ?? "" }
    /// "DV error repair" / "HDV error repair".
    var repairLabel: String { "\(tabHeader) error repair" }
    /// The toggle is enabled for a DV / HDV format (all of them can be repaired).
    var repairEnabled: Bool { selectedFormat?.supportsRetry ?? false }
    /// The modes in the picker: the first ones of the core's (HDV: only "Retry errors").
    var repairModes: Range<Int> { 0..<(kind == MARVIN_KIND_HDV ? 1 : Marvin.repairModeCount) }
    func repairModeAllowed(_ mode: Int) -> Bool { Marvin.repairModeAllowed(kind: kind, mode, deck: deckSlowPlay) }
    /// The picker: shows what applies, takes only what can be chosen.
    var repairModeIndex: Int {
        get { Marvin.repairModeEffective(kind: kind, repairMode, deck: deckSlowPlay) }
        set { if newValue != repairModeIndex && repairModeAllowed(newValue) { repairMode = newValue } }
    }
    var repairText: String { Marvin.repairModeText(kind: kind, repairModeIndex) }
    var repairNote: String { Marvin.repairModeNote(kind: kind, deck: deckSlowPlay) }
    /// Which settings belong to the mode: those of the retry, the speed for slow play.
    var repairRetries: Bool { Marvin.repairModeRetries(repairModeIndex) }
    var repairSlow: Bool { Marvin.repairModeSlow(repairModeIndex) }

    func slowSpeedAllowed(_ item: Int) -> Bool { Marvin.slowSpeedAllowed(item, missing: deckSpeedMissing) }
    /// "Speed to use for slow play": the item, Auto (0) while the deck does not have the speed chosen.
    var slowSpeedIndex: Int {
        get {
            let item = Marvin.slowSpeedItem(slowSpeed)
            return slowSpeedAllowed(item) ? item : 0
        }
        set { if newValue != slowSpeedIndex && slowSpeedAllowed(newValue) { slowSpeed = Marvin.slowSpeedValue(newValue) } }
    }
    var slowSpeedText: String { Marvin.slowSpeedText(slowSpeedIndex) }

    /// The whole tape will play slowly: the minutes of the two stops are tape time.
    private var slowTape: Bool { repairOn && Marvin.repairModeSlowTape(repairModeIndex) }
    var stopAfterLabel: String { Marvin.stopMinutesLabel(0, slowPlay: slowTape) }
    var stopNoSignalLabel: String { Marvin.stopMinutesLabel(1, slowPlay: slowTape) }

    /// Into the capture options. The retry winds the deck: only with `startDeck`.
    func applyRepair(to o: inout marvin_capture_opts_t, startDeck: Bool) {
        retryOptions.apply(to: &o)
        marvin_repair_apply(&o, kind, repairOn && repairEnabled ? 1 : 0, Int32(repairMode),
                            Int32(Marvin.slowSpeedValue(slowSpeedIndex)), deckSlowPlay)
        if !startDeck { o.retry = 0 }   // (the core then leaves out retry_slow too)
    }

    /// "dv" / "hdv": the settings key suffix.
    var settingsPrefix: String { kind == MARVIN_KIND_DV ? "dv" : "hdv" }

    func applyFormat(_ format: marvin_format_t) {
        wantedFormat = format
        if let f = formats.first(where: { $0.format == format }) { selectedFormat = f }
    }
}
