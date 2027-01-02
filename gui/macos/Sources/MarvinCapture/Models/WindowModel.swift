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
import Foundation
import Observation
import CMarvinCore

// MARK: - small value types

/// Severity of the transient info banner (InfoBar on Windows).
enum InfoSeverity { case info, success, warning, error }

/// A drained engine event, handed to `WindowModel.onEngineEvent` after the model applied it.
struct EngineEvent {
    var kind: marvin_event_kind_t
    var a: Int
    var text: String
}

/// Something the view layer should show as a modal alert (an abnormal capture end).
struct ModelAlert: Identifiable {
    let id = UUID()
    var title: String
    var message: String
    /// The last file the capture saved, for a "Show in Finder" button; "" = none.
    var savedFile = ""
}

/// A question to ask before a capture may start (the core's one about the destination,
/// "Replace existing file?"). Show them in order; any "no" cancels.
struct CaptureConfirmation: Identifiable {
    let id = UUID()
    var title: String
    var message: String
    /// The affirmative button ("Capture anyway", "Overwrite"); the other one is "Cancel".
    var primaryButton: String
}

/// The result of checking a capture: pass `opts` and `overwrite` to `startCapture` once every
/// confirmation was accepted.
struct CapturePlan {
    var opts: marvin_capture_opts_t
    var confirmations: [CaptureConfirmation]
    var overwrite: Bool
    /// The input the plan was made for: the Input menu stays usable while a confirmation sheet is open.
    var inputIndex: Int
}

enum DeckCommand {
    case play, pause, stop, ff, rew, eject

    var native: marvin_deck_cmd_t {
        switch self {
        case .play: MARVIN_DECK_CMD_PLAY
        case .pause: MARVIN_DECK_CMD_PAUSE
        case .stop: MARVIN_DECK_CMD_STOP
        case .ff: MARVIN_DECK_CMD_FF
        case .rew: MARVIN_DECK_CMD_REW
        case .eject: MARVIN_DECK_CMD_EJECT
        }
    }
}

/// Highest value of the last 10 s, for the meters' peak-hold tick.
struct PeakHold {
    private static let window = 10.0
    private let floor: Double
    private var samples: [(t: Double, v: Double)] = []

    init(floor: Double) { self.floor = floor }

    mutating func push(_ value: Double) -> Double {
        let now = ProcessInfo.processInfo.systemUptime
        samples.append((now, value))
        samples.removeAll { now - $0.t > Self.window }
        return samples.reduce(floor) { Swift.max($0, $1.v) }
    }
}

/// Stop flag shared with the device-watch thread.
private final class StopFlag: @unchecked Sendable {
    private let lock = NSLock()
    private var flag = false
    var isSet: Bool { lock.lock(); defer { lock.unlock() }; return flag }
    func set() { lock.lock(); flag = true; lock.unlock() }
}

// MARK: - the model

/// The whole window's state and behaviour: MainViewModel plus the non-view parts of MainWindow.xaml.cs
/// (startup, device watch, status tick, capture start/stop, close). All engine access goes through
/// `Marvin`; every text and enable rule comes from the core (`marvin_format_*`, `marvin_deck_cmd_allowed`, ...).
///
/// Update model: `start()` runs a 200 ms timer calling `tick()` (marvin_get_status + draining
/// marvin_poll_event) and a ~30 Hz meter timer; the device list is driven by a background thread blocked
/// in marvin_devices_wait. There is no other polling.
@MainActor @Observable
final class WindowModel {
    static let meterFloorDb = -60.0
    private static let meterDecayDbPerSecond = 30.0

    // MARK: seams and callbacks (set by the view layer / app delegate)

    @ObservationIgnored var preview: PreviewSink = MetalPreview()
    @ObservationIgnored var audio: AudioMonitor = CoreAudioMonitor()
    /// An abnormal capture end the user must see (not while closing or running command-line steps).
    @ObservationIgnored var onAlert: ((ModelAlert) -> Void)?
    /// Every drained engine event, after the model applied it.
    @ObservationIgnored var onEngineEvent: ((EngineEvent) -> Void)?
    /// `--exit-when-done`: the steps finished; quit with this exit code.
    @ObservationIgnored var onExitRequested: ((Int32) -> Void)?
    /// Runs at the end of every 200 ms tick (the close flow watches for READY here).
    @ObservationIgnored var afterTick: (() -> Void)?
    /// More tick listeners (Dock tile); run after `afterTick`.
    @ObservationIgnored var tickObservers: [() -> Void] = []
    /// A capture ended or failed (the same situations as the background notifications: not while
    /// closing): the Dock bounces if the app is in the background. `critical` = abnormal end.
    @ObservationIgnored var onAttention: ((_ critical: Bool) -> Void)?
    /// Set by the close flow so no dialog / notification fires for the stop the user asked for.
    /// Observable: the view shows the "Finalizing files…" overlay while it is set.
    var isFinalizingForClose = false
    /// The end text of a capture that failed while the close flow was finalising it (a file not
    /// written completely): the close flow stays open and shows it.
    @ObservationIgnored var quitEndError: String?
    /// The last file that capture saved, "" = none.
    @ObservationIgnored var quitEndFile = ""
    /// The abnormal end of the latest capture was already shown (or notified); cleared when a capture starts.
    @ObservationIgnored private var captureEndReported = true

    /// A capture is running, starting or being finalised according to a fresh read of the core, not the
    /// last tick (a minimised window lags up to a second): what quitting must stop and wait for.
    var captureActiveForClose: Bool {
        if isCapturing || captureStartPending { return true }
        if let s = session, let st = Marvin.status(s) { return Marvin.stateIsCapturing(st.state) }
        return false
    }

    // MARK: devices

    private(set) var devices: [DeviceItem] = []
    /// The core's entries `devices` was made from, in the same order (for the core's pick / remember rules).
    @ObservationIgnored private(set) var deviceInfos: [marvin_device_info_t] = []
    /// The last note pickInitialDevice showed (shown once, not on every list change).
    @ObservationIgnored private var lastPickNote = ""
    /// The picker's selection (a DeviceItem.id). Setting it loads that device's settings and opens it.
    var selectedDeviceID: String? {
        didSet { if selectedDeviceID != oldValue { selectedDeviceChanged() } }
    }
    private(set) var noDevices = true

    var selectedDevice: DeviceItem? { devices.first { $0.id == selectedDeviceID } }
    var hasSelectedDevice: Bool { selectedDevice != nil }
    /// The device picker: fixed while capturing, and disabled outright when there is nothing to pick.
    var deviceSelectEnabled: Bool { !isCapturing && !noDevices }
    /// The core's (platform-specific) hint shown while no device is found.
    let noDevicesHint = Marvin.noDevicesHint()

    /// The open device's list entry (the selection, if the list doesn't have it).
    private var openDevice: DeviceItem? { devices.first { $0.id == openedDeviceID } ?? selectedDevice }

    // MARK: session

    @ObservationIgnored private(set) var session: Marvin.Session?
    /// True while a session is open.
    var hasSession: Bool { session != nil }
    @ObservationIgnored private(set) var openedDeviceID: String?
    private(set) var sessionState: marvin_state_t = MARVIN_STATE_CLOSED
    private(set) var sessionStateText = "No device open"

    /// True from capture start until the core reports READY again (includes STOPPING / REWINDING).
    private(set) var isCapturing = false {
        didSet {
            guard isCapturing != oldValue else { return }
            if isCapturing {
                captureEndReported = false
            } else if sessionState == MARVIN_STATE_ERROR {
                // The ERROR state came by event while the capture still counted as running, which skipped
                // the release of the dead session: do it now that the capture is over.
                DispatchQueue.main.async { [weak self] in MainActor.assumeIsolated { self?.onDevicesChanged(sessionFailed: true) } }
            }
            refreshDevices()   // the open device's badge reads "Capturing"
            // The format settings apply at capture start: locked while capturing, like the other options.
            for o in allFormatOptions { o.isEditable = !isCapturing }
            for k in kindTabs { k.retryOptions.isEditable = !isCapturing }
        }
    }
    var isIdle: Bool { !isCapturing }

    /// False only when the core knows for sure that no camera is on the FireWire bus.
    private(set) var deckAvailable = true
    /// The deck ejects on command (status deck_can_eject: 1 yes, 0 no, -1 not known yet).
    private(set) var deckCanEject: Int32 = -1
    /// The playback speeds the deck does not have (status deck_speed_missing).
    private(set) var deckSpeedMissing: UInt32 = 0
    /// The items of the playback speed menu, with the deck's speeds as far as they are known.
    private(set) var deckSpeedLabels: [String] = Marvin.deckSpeeds.map(\.label)

    // MARK: enable rules (all from the core)

    private func captureAllowed(_ a: marvin_capture_action_t) -> Bool {
        Marvin.captureActionAllowed(state: sessionState, deckAvailable: deckAvailable, action: a)
    }
    private func deckAllowed(_ c: marvin_deck_cmd_t) -> Bool {
        Marvin.deckCmdAllowed(state: sessionState, deckAvailable: deckAvailable, deck: deckState, cmd: c)
    }

    /// Stop is possible while writing (or while a retry winds back); not while already finalising.
    var canStop: Bool { captureAllowed(MARVIN_CAPTURE_STOP) }
    /// The Capture / Stop button (analog) and the Manual capture / Stop button (DV/HDV).
    var captureEnabled: Bool { captureAllowed(isCapturing ? MARVIN_CAPTURE_STOP : MARVIN_CAPTURE_START_MANUAL) }
    /// DV/HDV Manual capture: only while video is arriving (core rule); while capturing it is the Stop
    /// button (no deck command), however the capture was started.
    var playAndCaptureEnabled: Bool {
        isCapturing ? captureAllowed(MARVIN_CAPTURE_STOP)
                    : Marvin.manualCaptureAllowed(state: sessionState, deckAvailable: deckAvailable, deck: deckState,
                                                  signal: signalLocked)
    }
    /// "Automatic rewind & capture" drives the deck, so it needs a camera. While capturing it stops capture and
    /// tape, however the capture was started.
    var dvAutoCaptureEnabled: Bool { captureAllowed(isCapturing ? MARVIN_CAPTURE_STOP_TAPE : MARVIN_CAPTURE_START_AUTO) }
    var deckRewEnabled: Bool { deckAllowed(MARVIN_DECK_CMD_REW) }
    var deckPlayEnabled: Bool { deckAllowed(MARVIN_DECK_CMD_PLAY) }
    var deckStopEnabled: Bool { deckAllowed(MARVIN_DECK_CMD_STOP) }
    var deckFfEnabled: Bool { deckAllowed(MARVIN_DECK_CMD_FF) }
    /// The "…" button with the playback speeds, and the items of its menu (one the deck lacks is greyed out).
    var deckSpeedEnabled: Bool {
        Marvin.deckSpeedButton(state: sessionState, deckAvailable: deckAvailable, deck: deckState)
    }
    func deckSpeedAllowed(_ speed: Marvin.DeckSpeed) -> Bool {
        Marvin.deckSpeedAllowed(state: sessionState, deckAvailable: deckAvailable, deck: deckState,
                                missing: deckSpeedMissing, index: speed.index)
    }
    /// The Eject button (marvin_deck_eject_button): only for a deck that ejects on command.
    var deckEjectShown: Bool {
        Marvin.deckEjectButton(state: sessionState, deckAvailable: deckAvailable, deck: deckState,
                               canEject: deckCanEject).shown
    }
    var deckEjectEnabled: Bool {
        Marvin.deckEjectButton(state: sessionState, deckAvailable: deckAvailable, deck: deckState,
                               canEject: deckCanEject).enabled
    }

    /// The capture has ended and its last file is being finished (an HDV remux can take minutes): the Stop
    /// buttons say so (the core's state text) instead of "Stop capture".
    var isFinishing: Bool { sessionState == MARVIN_STATE_STOPPING }
    var captureButtonText: String {
        isFinishing ? sessionStateText : isCapturing ? "Stop capture" : "Capture"
    }
    var manualCaptureTitle: String {
        isFinishing ? sessionStateText : isCapturing ? "Stop capture" : "Manual capture"
    }
    var manualCaptureHelp: String {
        if isCapturing { return Marvin.captureActionHelp(MARVIN_CAPTURE_STOP) }
        if !playAndCaptureEnabled {
            let why = Marvin.manualCaptureBlockText(deckAvailable: deckAvailable, deck: deckState, signal: signalLocked)
            if !why.isEmpty { return why }
        }
        return Marvin.captureActionHelp(MARVIN_CAPTURE_START_MANUAL)
    }
    /// The countdown line goes under the button the capture was started with only.
    var manualCaptureCaption: String? { isCapturing && !captureWithDeck && !captureSubtitle.isEmpty ? captureSubtitle : nil }
    var primaryDvTitle: String {
        isFinishing ? sessionStateText : isCapturing ? "Stop capture & stop tape" : "Automatic rewind & capture"
    }
    var primaryDvHelp: String {
        Marvin.captureActionHelp(isCapturing ? MARVIN_CAPTURE_STOP_TAPE : MARVIN_CAPTURE_START_AUTO)
    }
    var primaryDvCaption: String? { isCapturing && captureWithDeck && !captureSubtitle.isEmpty ? captureSubtitle : nil }
    /// Analog: the selected input while idle, the countdown (if any) while capturing.
    var analogCaptureCaption: String? {
        if isFinishing { return nil }
        if isCapturing { return captureSubtitle.isEmpty ? nil : captureSubtitle }
        return "Capture \(inputIndex == Int(MARVIN_INPUT_SVIDEO.rawValue) ? "S-Video" : "composite") input to file"
    }
    var analogCaptureHelp: String { isCapturing ? "Stops the capture" : "Records the analog input to the file" }

    /// Taskbar-style "Start capture" (analog Capture, DV/HDV Manual capture), same enable rule as that button.
    var dockStartEnabled: Bool { !isCapturing && (isDvInput ? playAndCaptureEnabled : captureEnabled) }
    /// "Stop capture" whenever the in-window stop buttons can stop.
    var dockStopEnabled: Bool { isCapturing && canStop }

    // MARK: input

    /// marvin_input_t order: DV, S-Video, Composite.
    var inputIndex = 0 {
        didSet {
            guard inputIndex != oldValue else { return }
            if let s = session, !loading {
                report(Marvin.setInput(s, inputIndex), "Could not switch the input")
                refreshControls()
            }
            saveSetting("gui.last_input", String(inputIndex))
            applyPreviewAspect()
            pushOutputHint()
        }
    }
    var isDvInput: Bool { inputIndex == Int(MARVIN_INPUT_DV.rawValue) }

    /// Per input (marvin_input_t order): nil when the core can bring it up, else its reason for the user
    /// (marvin_input_available; the analog inputs come back by themselves once the core has a source).
    private(set) var inputUnavailableText: [String?] = [nil, nil, nil]

    /// Re-reads which inputs the core has; an unavailable selected input falls back to DV.
    func refreshInputs() {
        let texts: [String?] = (0..<3).map { i in
            let a = Marvin.inputAvailable(i)
            return a.ok ? nil : (a.why.isEmpty ? Marvin.errorText(MARVIN_ERR_UNSUPPORTED) : a.why)
        }
        if texts != inputUnavailableText { inputUnavailableText = texts }
        if usableInput(inputIndex) != inputIndex { inputIndex = Int(MARVIN_INPUT_DV.rawValue) }
    }

    func isInputAvailable(_ i: Int) -> Bool { i >= 0 && i < inputUnavailableText.count && inputUnavailableText[i] == nil }

    /// The core's reason the analog inputs are off (nil while both are available), shown under the inputs.
    var analogUnavailableHint: String? { inputUnavailableText[1] ?? inputUnavailableText[2] }

    /// i if the core has that input, otherwise DV (a saved or command-line analog input).
    private func usableInput(_ i: Int) -> Int {
        i == Int(MARVIN_INPUT_DV.rawValue) || Marvin.inputAvailable(i).ok ? i : Int(MARVIN_INPUT_DV.rawValue)
    }
    /// 0 = analog panel, 1 = DV panel.
    var activePanelIndex: Int { isDvInput ? 1 : 0 }

    // MARK: analog

    private(set) var standards: [StdItem]
    var selectedStandard: StdItem? {
        didSet {
            guard let v = selectedStandard else { return }
            saveSetting("gui.std", String(v.std.rawValue))
            if let s = session, !loading, v != oldValue {
                report(Marvin.setStandard(s, v.std), "Could not set the video standard")
                refreshControls()   // hue is only meaningful for NTSC; the core flips `enabled`
            }
        }
    }

    let pictureSliders: [ControlSliderModel]
    let audioGain: ControlSliderModel
    /// Every decoder option (MARVIN_CTL_VIDEO_AGC ... MARVIN_CTL_COUNT - 1), shown or not.
    let allDecoderOptions: [ControlSliderModel]
    private var allSliders: [ControlSliderModel] { pictureSliders + [audioGain] + allDecoderOptions }

    /// Hardware or software decoder: at the top of the Additional options popover, with its note.
    var decoderChoice: ControlSliderModel { allDecoderOptions.first { $0.control == MARVIN_CTL_DECODER }! }
    var softwareDecoder: Bool { decoderChoice.value != 0 }

    /// The chosen decoder's options in display order (the core's list, marvin_decoder_option_list),
    /// under the video standard; the decoder choice itself is `decoderChoice`.
    var decoderOptions: [ControlSliderModel] {
        let sw = softwareDecoder
        var list = [marvin_control_t](repeating: MARVIN_CTL_DECODER, count: Int(MARVIN_CTL_COUNT.rawValue))
        let n = Int(marvin_decoder_option_list(sw ? 1 : 0, &list, Int32(list.count)))
        return list.prefix(n).compactMap { c in
            c == MARVIN_CTL_DECODER ? nil : allDecoderOptions.first { $0.control == c }
        }
    }

    /// The header of the group an option starts in the list of the decoder chosen now, else "".
    func decoderGroupHeader(_ o: ControlSliderModel) -> String {
        String(cString: marvin_control_group(o.control, softwareDecoder ? 1 : 0))
    }

    /// Sets every option shown back to its default (the video standard and the decoder choice stay).
    func resetDecoderOptions() {
        for o in decoderOptions { o.resetToDefault() }
    }

    /// Empty until the encoder probe is done (`refreshFormats`).
    private(set) var analogFormats: [FormatItem] = []
    var analogFormat: FormatItem? = nil {
        didSet {
            analogFormatOptions.format = analogFormat?.format
            if let f = analogFormat { saveSetting("gui.format_analog", String(f.format.rawValue)) }
            applyPreviewAspect()
            pushOutputHint()
        }
    }
    /// A saved or command-line analog format the list may not have yet (see `refreshFormats`).
    @ObservationIgnored private var wantedAnalogFormat: marvin_format_t?

    /// The format settings the user chose (deinterlace, quality, FFV1 compression), stored per device.
    let formatChoices: FormatChoices
    /// The analog format's settings, behind the gear next to its picker.
    let analogFormatOptions: FormatOptionsModel
    private var allFormatOptions: [FormatOptionsModel] {
        [analogFormatOptions, dvSettings.formatOptions, hdvSettings.formatOptions]
    }

    /// File base name; also passed as the title (the core stores it where the format has one).
    var analogName = "analog" { didSet { analogOutputChanged("gui.name_analog", analogName) } }
    var analogOutputDir = WindowModel.defaultOutputDir() { didSet { analogOutputChanged("gui.dir_analog", analogOutputDir) } }
    var analogOutputPath: String { Self.combinePath(analogOutputDir, analogName) }

    private func analogOutputChanged(_ key: String, _ value: String) {
        saveSetting(key, value)
        pushOutputHint()
    }

    /// Stop after this long without signal (minutes); 0 = never. Analog's own setting.
    var analogIdleStopMinutes = 5 { didSet { saveSetting("gui.idle_analog", String(analogIdleStopMinutes)) } }
    /// Stop after this long of capture time (minutes), signal or not; 0 = never.
    var analogMaxDurationMinutes = 0 { didSet { saveSetting("gui.duration_analog", String(analogMaxDurationMinutes)) } }
    /// Aspect override for analog sources (marvin_aspect_t order: Auto, 4:3, 16:9): the user's choice, kept
    /// while the picker is disabled.
    var analogAspectIndex = 0 {
        didSet {
            saveSetting("gui.aspect_analog", String(analogAspectIndex))
            applyPreviewAspect()
        }
    }
    /// The analog aspect picker is enabled only for a format that stores an aspect (every analog format does today).
    var analogAspectEnabled: Bool { analogFormat?.supportsAspect ?? false }
    /// The analog aspect the file and the preview use: the choice, or Auto while the picker is disabled.
    var analogEffectiveAspectIndex: Int { analogAspectEnabled ? analogAspectIndex : 0 }
    /// Tooltip of the analog aspect picker, from the core.
    var analogAspectHelp: String { analogFormat.map { Marvin.formatAspectHelp($0.format) } ?? "" }
    /// Tooltip of the analog name field, from the core: whether the selected format stores the title.
    var analogNameHelp: String { Marvin.formatTitleHelp(input: MARVIN_INPUT_SVIDEO, analogFormat?.format, hdv: nil) }

    // MARK: DV / HDV

    /// File base name for DV and HDV; also passed as the title (the core stores it in each file whose format
    /// has one).
    var dvName = "tape" { didSet { dvOutputChanged("gui.name_dv", dvName) } }
    var dvOutputDir = WindowModel.defaultOutputDir() { didSet { dvOutputChanged("gui.dir_dv", dvOutputDir) } }
    var dvOutputPath: String { Self.combinePath(dvOutputDir, dvName) }

    private func dvOutputChanged(_ key: String, _ value: String) {
        saveSetting(key, value)
        pushOutputHint()
    }

    let dvSettings: KindSettingsModel
    let hdvSettings: KindSettingsModel
    var kindTabs: [KindSettingsModel] { [dvSettings, hdvSettings] }
    /// Tooltip of the DV / HDV name field, from the core: which of the DV and HDV formats store the title.
    var dvNameHelp: String {
        Marvin.formatTitleHelp(input: MARVIN_INPUT_DV, dvSettings.selectedFormat?.format, hdv: hdvSettings.selectedFormat?.format)
    }

    /// DV / HDV file-options tab. Follows the detected stream; remembered for the next start.
    var selectedKindTabIndex = 0 {
        didSet { saveSetting("gui.last_kind", String(selectedKindTabIndex)) }
    }

    private(set) var deckState: marvin_deck_state_t = MARVIN_DECK_UNKNOWN
    private(set) var isRewChecked = false
    private(set) var isPlayChecked = false
    private(set) var isStopChecked = false
    private(set) var isFfChecked = false
    private(set) var deckBusy = false
    @ObservationIgnored private var lastStreamKind: marvin_kind_t = MARVIN_KIND_DV
    /// DV or HDV is arriving now (the last status).
    @ObservationIgnored private var streaming = false
    /// The tab whose options a capture takes: that of the stream arriving, else the one shown.
    private var captureKind: KindSettingsModel {
        (streaming ? lastStreamKind == MARVIN_KIND_HDV : selectedKindTabIndex == 1) ? hdvSettings : dvSettings
    }

    // MARK: preview strip

    /// Muted unless the user unmuted last time (a live monitor next to the source's microphone is a feedback loop).
    var isMuted = true {
        didSet {
            guard isMuted != oldValue else { return }
            saveGlobalSetting("gui.muted", isMuted ? "1" : "0")
            audio.isMuted = isMuted
            if let s = session {
                // The core only keeps the PCM ring filled while monitoring is wanted.
                Marvin.monitorEnable(s, !isMuted)
                if isMuted { audio.stop() } else { audio.start() }
            }
        }
    }
    /// A frame was presented within the last second (set from the preview sink every tick).
    var previewHasVideo = false
    /// Display aspect the preview frame is sized to (TrackPreviewAspect): what the preview reports for
    /// the frames on screen, else 16:9 when the active aspect override is 16:9, else 4:3.
    private(set) var previewDar = Dar(num: 4, den: 3)
    struct Dar: Equatable { var num: Int; var den: Int }

    private func trackPreviewAspect() {
        var d = Dar(num: 4, den: 3)
        if previewHasVideo, let f = preview.frameDar, f.num > 0, f.den > 0 {
            d = Dar(num: f.num, den: f.den)
        } else if activeAspectIndex == 2 {   // marvin_aspect_t order: Auto, 4:3, 16:9
            d = Dar(num: 16, den: 9)
        }
        if d != previewDar { previewDar = d }
    }

    /// What a click on the mute button does.
    var muteActionName: String { isMuted ? "Unmute" : "Mute" }
    /// The message box floating over the preview (black while there is no picture): its text and whether it
    /// shows. With a session both come from the core (marvin_preview_message, in applyStatus); without one it
    /// shows the model's own text (no device, opening, ...).
    private(set) var noVideoText = "No device open"
    private(set) var previewBoxVisible = true
    /// Below that text once a capture has ended, until video comes in again: its counts, or ""
    /// (marvin_preview_capture_info).
    private(set) var captureInfoText = ""
    /// "Saved tape-0001.avi" above those counts, with the "Show in Finder" button; "" = none.
    private(set) var savedFileText = ""
    /// The last file the last capture saved, whole path, until the next capture; "" = none.
    private(set) var savedFilePath = ""

    /// The saved file selected in Finder, else the output folder (the status bar's storage item).
    func showOutputInFinder() {
        if savedFilePath.isEmpty { Self.showInFinder(isDvInput ? dvOutputDir : analogOutputDir) }
        else { Self.showInFinder(savedFilePath) }
    }

    /// Finder on a file (selected) or a folder; a path that is gone: the nearest folder that is there.
    static func showInFinder(_ path: String) {
        guard !path.isEmpty else { return }
        var url = URL(fileURLWithPath: path)
        var isDir: ObjCBool = false
        if FileManager.default.fileExists(atPath: url.path, isDirectory: &isDir), !isDir.boolValue {
            NSWorkspace.shared.activateFileViewerSelecting([url])
            return
        }
        while !FileManager.default.fileExists(atPath: url.path), url.path != "/" { url.deleteLastPathComponent() }
        NSWorkspace.shared.open(url)
    }

    /// No-signal timeout running during a capture: text and a bar that shrinks to 0.
    private(set) var noSignalCountdownVisible = false
    private(set) var noSignalCountdownText = ""
    private(set) var noSignalCountdownFraction = 0.0   // 1 = full timeout left, 0 = stopping
    /// The running capture was started with "Automatic rewind & capture" (the core drives the deck).
    private(set) var captureWithDeck = false
    /// Second line of the button the running capture was started with: "Stopping in 4m12s", or "".
    private(set) var captureSubtitle = ""
    @ObservationIgnored private var activeIdleStopS = 0.0
    @ObservationIgnored private var activeDurationS = 0.0

    /// Dock-progress mode and fraction as decided by the core from the last status.
    private(set) var progressMode: marvin_progress_mode_t = MARVIN_PROGRESS_NONE
    private(set) var progressFraction = 0.0

    /// Progress bar in the preview pane while the device is being prepared.
    private(set) var progressVisible = false
    private(set) var progressIndeterminate = true
    private(set) var progressValue = 0.0

    /// The aspect override (marvin_aspect_t index) that applies to what is arriving right now; Auto where that
    /// kind's format stores no aspect (its picker is disabled).
    var activeAspectIndex: Int {
        !isDvInput ? analogEffectiveAspectIndex
                   : (lastStreamKind == MARVIN_KIND_HDV ? hdvSettings : dvSettings).effectiveAspectIndex
    }
    @ObservationIgnored private var appliedAspect: Int?

    private func applyPreviewAspect() {
        guard let s = session else { appliedAspect = nil; return }
        let a = activeAspectIndex
        if appliedAspect != a {
            Marvin.setAspect(s, a)
            appliedAspect = a
        }
    }

    /// Tells the core where the next capture would go, so the status can report free space and time
    /// left before capturing starts.
    func pushOutputHint() {
        guard !loading, let s = session, !isCapturing else { return }
        // as "Automatic rewind & capture": the core shows what it knows about the deck when that retries
        Marvin.setOutputHint(s, buildCaptureOpts(startDeck: true))
    }

    // MARK: status bar

    private(set) var statusLine = "Idle"
    /// First status-bar item: the file being written while capturing, else state / error.
    private(set) var statusShortText = "No device open"
    /// "Capturing" (and the retry, while it works on a section) while a capture runs, else "".
    private(set) var statusSubText = ""
    private(set) var timecode = "--:--:--:--"
    /// The tape timecode for DV/HDV, the time since capture start for analog.
    private(set) var statusTimeText = "--:--:--:--"
    private(set) var statusTimeTip = "Tape timecode"
    /// Recording date and time from the tape (DV / HDV), "" when there is none.
    private(set) var recDateText = ""
    private(set) var deckStateText = "Deck: —"
    /// Tooltip / accessibility label of the deck status, from the core ("Deck: Playing\nWaiting for the deck to respond" while busy).
    private(set) var deckTip = "Deck: —"
    private(set) var signalLocked = false
    private(set) var signalLockText = "No signal"
    private(set) var signalTypeText = ""
    private(set) var signalTip = "No device open"
    private(set) var framesTotalText = "0 · 0 err · 0 missed"
    private(set) var statusTip = ""
    private(set) var storageTip = ""
    private(set) var storageFreeText = ""
    private(set) var framesTip = ""
    /// A click on the frame counter resets it now (no video coming in; the core's rule).
    private(set) var framesResettable = false
    private(set) var sizeText = "0 B"
    // The meters are pushed into AppKit views (LevelMeterView), not observed: a 30 Hz change must not
    // run the SwiftUI graph. Only the accessibility text is observed (refreshed at most every 0.5 s).
    @ObservationIgnored private(set) var audioPeakLeft = WindowModel.meterFloorDb
    @ObservationIgnored private(set) var audioPeakRight = WindowModel.meterFloorDb
    @ObservationIgnored private(set) var audioHoldLeft = WindowModel.meterFloorDb
    @ObservationIgnored private(set) var audioHoldRight = WindowModel.meterFloorDb
    @ObservationIgnored weak var leftMeter: LevelMeterView?
    @ObservationIgnored weak var rightMeter: LevelMeterView?
    private(set) var meterAccessibilityText = "silent"
    @ObservationIgnored private var meterTextTime = 0.0
    private(set) var windowTitle = "MarvinCapture"
    private(set) var tapePercent = -1
    private(set) var lastLogLine = ""
    private(set) var diskLow = false
    private(set) var hasDiskInfo = false

    // Transient info banner.
    private(set) var infoOpen = false
    private(set) var infoTitle = ""
    private(set) var infoMessage = ""
    private(set) var infoSeverity = InfoSeverity.info
    /// Optional button on the banner (the update notice's "Download"); nil = none.
    private(set) var infoActionTitle: String?
    private(set) var infoActionURL: URL?

    func showInfo(_ title: String, _ message: String, _ severity: InfoSeverity) {
        infoActionTitle = nil
        infoActionURL = nil
        infoTitle = title
        infoMessage = message
        infoSeverity = severity
        infoOpen = true
    }

    func dismissInfo() { infoOpen = false }

    /// Opens the banner's action link (if any) and closes the banner.
    func performInfoAction() {
        if let url = infoActionURL { NSWorkspace.shared.open(url) }
        infoOpen = false
    }

    /// Shows the update notice once, in the background (first instance only). The core downloads the version
    /// file at most once a week and remembers the answer (marvin_update_refresh), so the notice comes back at every
    /// start until the app is updated. Fail-soft: nothing is shown when the check fails with nothing remembered,
    /// is disabled (MARVIN_UPDATE_URL empty) or there is no newer version.
    private func checkForUpdate() {
        guard Instance.isPrimary else { return }
        Task.detached(priority: .utility) {
            let found = Marvin.checkForUpdate(timeoutMs: 5000)  // blocks on the network: never on the main thread
            guard let found else { return }
            await MainActor.run { [weak self] in self?.showUpdate(found) }
        }
    }

    private func showUpdate(_ u: Marvin.UpdateInfo) {
        // Don't replace an error / warning the user still has to read.
        if infoOpen && (infoSeverity == .error || infoSeverity == .warning) { return }
        let notes = u.notes.trimmingCharacters(in: .whitespacesAndNewlines)
        showInfo("Update available", notes.isEmpty ? u.summary : "\(u.summary)\n\(notes)", .info)
        if !u.downloadURL.isEmpty, let url = URL(string: u.downloadURL) {
            infoActionTitle = "Download"
            infoActionURL = url
        }
    }

    private func report(_ st: marvin_status_t, _ what: String) {
        if st != MARVIN_OK { showInfo(what, Marvin.errorText(st), st == MARVIN_ERR_STATE ? .warning : .error) }
    }

    // MARK: launch / script

    @ObservationIgnored private var script: Marvin.Script?
    @ObservationIgnored private var scriptDevice = ""
    @ObservationIgnored private var scriptSettings: marvin_script_settings_t?
    @ObservationIgnored private var pendingScript = false
    /// True while the command line's steps run (no dialogs then; the script reports by exit code).
    private(set) var scriptRunning = false

    // MARK: lifecycle state

    @ObservationIgnored private var startupDone = false
    /// The core's device watcher has not made its first list yet (the list is empty meanwhile).
    @ObservationIgnored private(set) var devicesPending = false
    /// Startup is waiting for that first list to pick and open the device.
    @ObservationIgnored private var selectWhenListed = false
    @ObservationIgnored private var loading = false
    @ObservationIgnored private var settingsScope: String?
    @ObservationIgnored private(set) var isClosing = false
    /// False while the window is minimised, fully covered or the app is hidden (set by the window
    /// controller). Nothing is on screen to update then: the meters stop and the status is applied at
    /// 1 Hz (unless capturing / closing), so SwiftUI and Core Animation stay idle.
    @ObservationIgnored private var uiVisible = true
    @ObservationIgnored private var hiddenTicks = 0
    func setUIVisible(_ v: Bool) {
        guard v != uiVisible else { return }
        uiVisible = v
        if v { tick() }   // catch up at once
    }
    @ObservationIgnored private var statusTimer: Timer?
    @ObservationIgnored private var meterTimer: Timer?
    @ObservationIgnored private let watchStop = StopFlag()
    @ObservationIgnored private var deviceWatch: Thread?
    /// When marvin_capture_start was accepted (the core starts asynchronously: the state stays READY for a
    /// moment). Stops a quick second click from planning and starting another capture.
    @ObservationIgnored private var startRequestedAt: Double?
    @ObservationIgnored private let keepAwake = KeepAwake()
    @ObservationIgnored private var holdLeft = PeakHold(floor: WindowModel.meterFloorDb)
    @ObservationIgnored private var holdRight = PeakHold(floor: WindowModel.meterFloorDb)
    @ObservationIgnored private var meterAccL = -Double.infinity
    @ObservationIgnored private var meterAccR = -Double.infinity
    @ObservationIgnored private var meterLastTick = 0.0

    // MARK: init

    init() {
        // Initial values are assigned in init, which does not run the observers: a default must not be
        // saved over a stored setting before it is loaded. The format lists stay empty until the encoder
        // probe is done (probeEncoders, refreshFormats): listing them would run it on the main thread.
        let choices = FormatChoices()
        formatChoices = choices
        analogFormatOptions = FormatOptionsModel(choices: choices, analog: true)
        dvSettings = KindSettingsModel(kind: MARVIN_KIND_DV, tabHeader: "DV", choices: choices)
        hdvSettings = KindSettingsModel(kind: MARVIN_KIND_HDV, tabHeader: "HDV", choices: choices)

        let std = Marvin.stdList().map { StdItem(std: $0, name: Marvin.stdName($0)) }
        standards = std
        selectedStandard = std[0]

        // The slider callbacks need `self`, which is not usable before all properties are set.
        var onSlider: (marvin_control_t, Int) -> Void = { _, _ in }
        let forward: (marvin_control_t, Int) -> Void = { c, v in onSlider(c, v) }
        pictureSliders = [MARVIN_CTL_BRIGHTNESS, MARVIN_CTL_CONTRAST, MARVIN_CTL_SATURATION, MARVIN_CTL_HUE, MARVIN_CTL_SHARPNESS]
            .map { ControlSliderModel($0, onChanged: forward) }
        audioGain = ControlSliderModel(MARVIN_CTL_AUDIO_GAIN, isDb: true, onChanged: forward)
        allDecoderOptions = (MARVIN_CTL_VIDEO_AGC.rawValue..<MARVIN_CTL_COUNT.rawValue).map { raw in
            ControlSliderModel(marvin_control_t(rawValue: raw), onChanged: forward)
        }
        onSlider = { [unowned self] c, v in MainActor.assumeIsolated { self.sliderChanged(c, v) } }

        for tab in kindTabs {
            tab.onChanged = { [unowned self] k, field in self.kindChanged(k, field) }
            tab.retryOptions.onChanged = { [unowned self, unowned tab] _ in self.saveKindSettings(tab) }
        }
        formatChoices.onChanged = { [unowned self] field in self.formatChoiceChanged(field) }
        refreshInputs()
        probeEncoders()
    }

    private func formatChoiceChanged(_ field: FormatChoices.Field) {
        let c = formatChoices
        switch field {
        case .deinterlaceAnalog: saveSetting("gui.deinterlace_analog", String(c.deinterlaceAnalog))
        case .deinterlaceDv: saveSetting("gui.deinterlace_dv", String(c.deinterlaceDv))
        case .qualityAnalog: saveSetting("gui.quality_analog", String(c.qualityAnalog))
        case .qualityDv: saveSetting("gui.quality_dv", String(c.qualityDv))
        case .pcmAudio: saveSetting("gui.pcm_audio", String(c.pcmAudio))
        case .pcmAudioMkv: saveSetting("gui.pcm_audio_mkv", String(c.pcmAudioMkv))
        case .timecodeTrack: saveSetting("gui.timecode_track", String(c.timecodeTrack))
        }
        pushOutputHint()
    }

    /// Finds out once which H.264 / HEVC encoders this machine has (marvin_encoders_probe opens each, 50-300 ms;
    /// blocking, so off the main thread), then fills the format lists, which offer those formats only where
    /// the encoder opened. Runs from init, as early as possible.
    private func probeEncoders() {
        Task.detached(priority: .userInitiated) {
            Marvin.encodersProbe()
            await MainActor.run { [weak self] in self?.refreshFormats() }
        }
    }

    /// (Re)fills the analog, DV and HDV format lists (marvin_formats; returns at once after the probe). A saved
    /// or command-line choice that arrived while the lists were empty is selected now; a format this machine
    /// does not offer falls back to the kind's default on screen, without overwriting the stored choice.
    func refreshFormats() {
        let wasLoading = loading
        loading = true
        let keep = analogFormat?.format ?? wantedAnalogFormat
        analogFormats = FormatItem.formats(for: MARVIN_KIND_ANALOG)
        analogFormat = analogFormats.first { $0.format == keep } ?? analogFormats.first(where: \.isDefault) ?? analogFormats.first
        for k in kindTabs { k.refreshFormats() }
        loading = wasLoading
        pushOutputHint()
    }

    /// Selects an analog format (saved or from the command line), now or once the list has it.
    private func selectAnalogFormat(_ format: marvin_format_t) {
        wantedAnalogFormat = format
        if let f = analogFormats.first(where: { $0.format == format }) { analogFormat = f }
    }

    private func sliderChanged(_ c: marvin_control_t, _ value: Int) {
        if let s = session {
            Marvin.setControl(s, c, value)
            // an AGC switch enables its fixed gain, and so on: the core says which
            if c.rawValue >= MARVIN_CTL_VIDEO_AGC.rawValue { refreshControls() }
        } else if c == MARVIN_CTL_DECODER {
            updateDecoderTexts()
        }
        saveSetting("gui.control_\(c.rawValue)", String(value))
        for linked in Marvin.controlLinked(c, value) {
            // comes back here: applied and saved
            allSliders.first { $0.control == linked.control }?.value = linked.value
        }
    }

    private func kindChanged(_ k: KindSettingsModel, _ field: KindSettingsModel.Field) {
        saveKindSettings(k)
        if field == .format || field == .aspect {
            applyPreviewAspect()   // a format without an aspect makes it Auto
            pushOutputHint()
        } else if field == .repair {
            pushOutputHint()
        }
    }

    /// Re-applies the last-used proc-amp / gain values to a freshly opened device.
    private func applySavedControls() {
        guard let s = session else { return }
        for slider in allSliders {
            if let v = Int(loadSetting("gui.control_\(slider.control.rawValue)")) {
                Marvin.setControl(s, slider.control, v)
            }
        }
    }

    private func updateDecoderTexts() {
        let sw = softwareDecoder
        for option in allDecoderOptions { option.setDecoder(software: sw) }
    }

    private func refreshLiveTexts() {
        guard let s = session else { return }
        for option in allDecoderOptions
        where option.control == MARVIN_CTL_VIDEO_GAIN || option.control == MARVIN_CTL_SW_AUTO_GAIN {
            let text = Marvin.controlLiveText(s, option.control)
            if text != option.liveText { option.liveText = text }
        }
    }

    /// With the software decoder's automatic gain the video gain slider is disabled and shows the gain the
    /// decoder has set now (the core returns it as the value): re-read it every tick, only while disabled.
    /// `load(from:)` does not write it back (the user's fixed gain stays).
    private func refreshLiveGain() {
        guard let s = session,
              let gain = allDecoderOptions.first(where: { $0.control == MARVIN_CTL_VIDEO_GAIN }),
              !gain.isEnabled,
              let info = Marvin.control(s, MARVIN_CTL_VIDEO_GAIN),
              info.enabled == 0, Int(info.value) != gain.value else { return }
        gain.load(from: info)
    }

    func refreshControls() {
        defer { updateDecoderTexts() }
        guard let s = session else { return }
        for slider in allSliders {
            if let info = Marvin.control(s, slider.control) { slider.load(from: info) }
        }
    }

    // MARK: start / shutdown

    /// Hands over the parsed command line (AppModel). Call before `start()`.
    func configureLaunch(script: Marvin.Script?) {
        self.script = script
        guard let script else { return }
        scriptDevice = script.device
        // --device may be a recording to replay: the core lists it as "replay:<name>" once registered.
        if !scriptDevice.isEmpty, FileManager.default.fileExists(atPath: scriptDevice) {
            Marvin.setReplayFile(scriptDevice)
            scriptDevice = "replay:" + (scriptDevice as NSString).lastPathComponent
        }
        scriptSettings = script.settings()
        pendingScript = script.needsSession
    }

    /// Startup (RootGrid_Loaded): global settings, device list, pick + open the device, timers, device watch.
    func start() {
        loadGlobalSettings()
        if let m = preview as? MetalPreview, let why = m.unavailableReason {
            showInfo("Preview unavailable", "Metal could not be initialised: \(why)", .warning)
        }
        refreshDevices()
        if devicesPending {
            selectWhenListed = true   // the device watch reports the first list (onDevicesChanged)
        } else {
            selectStartupDevice()
        }

        statusTimer = makeTimer(interval: 0.2, tolerance: 0.04) { [unowned self] in self.tick() }
        meterTimer = makeTimer(interval: 1.0 / 30.0, tolerance: 0.01) { [unowned self] in self.updateMeters() }
        startDeviceWatch()
        checkForUpdate()
    }

    private func makeTimer(interval: TimeInterval, tolerance: TimeInterval, _ body: @escaping @MainActor () -> Void) -> Timer {
        // .common: ticks keep running during menu tracking and live resize.
        let t = Timer(timeInterval: interval, repeats: true) { _ in MainActor.assumeIsolated { body() } }
        t.tolerance = tolerance   // lets the system coalesce the wakeups
        RunLoop.main.add(t, forMode: .common)
        return t
    }

    /// The device to start with, once the core has listed the devices: launch preset, else last used,
    /// else the first usable one.
    private func selectStartupDevice() {
        // Selecting the device loads its own settings; the command-line settings go on top of them.
        selectedDeviceID = pickInitialDevice(preferred: script == nil || scriptDevice.isEmpty ? nil : scriptDevice)
        if script != nil, let s = scriptSettings { applyScriptSettings(s) }
        startupDone = true
        openSelectedIfNeeded()
    }

    /// Stops the timers and the device watch, closes the session and waits until it is closed (files
    /// finalised; the close flow has waited for READY first).
    func shutdown() {
        isClosing = true
        Marvin.uiHeartbeat(false)
        statusTimer?.invalidate(); statusTimer = nil
        meterTimer?.invalidate(); meterTimer = nil
        watchStop.set()
        Marvin.devicesWake()
        closeSession()
        // marvin_close_async: wait for it, so the files are finalised and the device let go before the process ends
        if Marvin.closeWait(timeoutMs: 60_000) > 0 {
            ConsoleOutput.write("warning: a device was still being closed when the program ended")
        }
        keepAwake.set(false)
    }

    // MARK: devices: list, pick, open, close

    /// Rebuilds the list from the core's device watcher (marvin_devices_list: never waits for USB), only when
    /// something visible changed. While the first list is being made nothing changes; the device watch
    /// then calls this again.
    func refreshDevices() {
        guard let infos = Marvin.devicesList() else {
            devicesPending = true
            if session == nil {
                noVideoText = Marvin.devicesListText(-1)
                statusShortText = noVideoText
            }
            return
        }
        devicesPending = false
        deviceInfos = infos
        let fresh = infos.map { info -> DeviceItem in
            let id = info.idString
            return DeviceItem(info, capturingHere: isCapturing && id == openedDeviceID)
        }
        let same = fresh.count == devices.count && zip(fresh, devices).allSatisfy { $0.sameRow(as: $1) }
        if !same { devices = fresh }
        noDevices = devices.isEmpty
        if session == nil {
            noVideoText = Marvin.devicesListText(devices.count)
            statusShortText = noVideoText
        }
        if let keep = selectedDeviceID, !devices.contains(where: { $0.id == keep }) {
            selectedDeviceID = nil
        }
    }

    /// The device to open while none is open (startup, device list changes): the core's rule
    /// (marvin_device_pick_initial: --device, else the one used last time, else the first usable one).
    /// When that is not the device asked for / used last time the core says so, shown once.
    func pickInitialDevice(preferred: String?) -> String? {
        let (i, note) = Marvin.devicePickInitial(deviceInfos, wanted: preferred, remembered: loadGlobalSetting("gui.last_device"))
        if !note.isEmpty, note != lastPickNote { showInfo("", note, i >= 0 ? .info : .warning) }
        lastPickNote = note
        return i >= 0 && i < devices.count ? devices[i].id : nil
    }

    private func selectedDeviceChanged() {
        guard let dev = selectedDevice else { return }   // transient nil: never close on it
        if !isCapturing {
            let scope = Marvin.deviceSettingsPrefix(serial: dev.serial, id: dev.id)
            if scope != settingsScope {
                settingsScope = scope
                loadSettings()
            }
        }
        openSelectedIfNeeded()
    }

    /// Opens the selected device unless it is already the open one (never while capturing).
    func openSelectedIfNeeded() {
        guard startupDone, !isCapturing, let dev = selectedDevice, dev.id != openedDeviceID else { return }
        if openSelectedDevice() {
            refreshDevices()   // this device's badge flips to "Open" (OPEN_HERE)
        }
    }

    /// Opens `selectedDevice`, closing whatever was open before.
    @discardableResult
    func openSelectedDevice() -> Bool {
        closeSession()
        guard let dev = selectedDevice else {
            noVideoText = noDevices ? "No devices found" : "No device selected"
            return false
        }
        guard dev.isUsable else {
            showInfo(dev.name, dev.openProblem ?? "This device can't be opened right now.", .warning)
            noVideoText = dev.statusText
            return false
        }
        let (status, opened) = Marvin.open(dev.id)
        guard status == MARVIN_OK, let s = opened else {
            showInfo("Could not open the device", "\(dev.name): \(Marvin.errorText(status))", .error)
            noVideoText = "Could not open the device"
            return false
        }
        session = s
        openedDeviceID = dev.id
        if let info = deviceInfos.first(where: { $0.idString == dev.id }) {
            let remember = Marvin.deviceRememberValue(info)  // "" for a replay file: keep the last unit
            if !remember.isEmpty {
                saveGlobalSetting("gui.last_device", remember)
                Marvin.deviceRecentAdd(info)
            }
        }
        lastPickNote = ""

        appliedAspect = nil
        applyPreviewAspect()
        Marvin.monitorEnable(s, !isMuted)
        audio.isMuted = isMuted
        audio.attach(session: s)
        if !isMuted { audio.start() }
        preview.attach(session: s)
        // the standard and the controls first: the input's bring-up opens with them (the decoder
        // choice picks the image, acap or araw), not with the defaults and then again
        if let std = selectedStandard { Marvin.setStandard(s, std.std) }
        applySavedControls()
        report(Marvin.setInput(s, inputIndex), "Could not prepare the device")
        refreshControls()
        noVideoText = "Preparing device…"
        pushOutputHint()
        return true
    }

    /// Closes the session: marvin_close_async, so this does not wait for the device (the core closes it on a
    /// thread of its own; a reopen of the same device waits for that on its worker). Callers stop the
    /// capture and wait for READY first (see the close flow).
    func closeSession() {
        guard let s = session else { return }
        openedDeviceID = nil
        reportUndrainedEnd(s)
        audio.stop()
        audio.detach()      // never call into a closed session
        preview.detach()
        Marvin.close(s)
        session = nil
        sessionState = MARVIN_STATE_CLOSED
        sessionStateText = "No device open"
        statusShortText = "No device open"
        isCapturing = false
        previewHasVideo = false
        previewBoxVisible = true
        captureInfoText = ""
        savedFileText = ""
        savedFilePath = ""
    }

    /// Handles what the session still holds before it is closed: events are drained only while a session
    /// exists, so an abnormal end that arrived since the last tick would be lost with it. If its
    /// CAPTURE_ENDED was never seen, the status still has the reason and text (the core keeps them until
    /// the next capture starts).
    private func reportUndrainedEnd(_ s: Marvin.Session) {
        while let e = Marvin.pollEvent(s) { handleEvent(e) }
        guard !isClosing, !captureEndReported, let st = Marvin.status(s),
              Marvin.stopReasonAbnormal(st.stop_reason) else { return }
        afterEvent(Marvin.Event(kind: MARVIN_EVT_CAPTURE_ENDED, a: Int(st.stop_reason.rawValue), text: cString(st.stop_text)))
    }

    // MARK: device watch

    /// Device list updates without polling: a background thread blocks in marvin_devices_wait (plug/unplug,
    /// or another window taking or releasing a device) and hands each change to the main actor.
    private func startDeviceWatch() {
        let stop = watchStop
        let t = Thread { [weak self] in
            while !stop.isSet {
                let r = Marvin.devicesWait(timeoutMs: 60_000)
                if stop.isSet { break }
                if r < 0 { Thread.sleep(forTimeInterval: 2) }   // no notifications available: slow rescan
                if r != 0 {
                    DispatchQueue.main.async { MainActor.assumeIsolated { self?.onDevicesChanged() } }
                }
            }
        }
        t.name = "Device watch"
        t.qualityOfService = .utility
        deviceWatch = t
        t.start()
    }

    /// `sessionFailed`: called because the open session went to ERROR (not by a device-list change); it is
    /// only dropped then if its device has gone from the list.
    private func onDevicesChanged(sessionFailed: Bool = false) {
        guard !isClosing else { return }
        refreshDevices()
        if selectWhenListed {
            if !devicesPending {
                selectWhenListed = false
                selectStartupDevice()
            }
            return
        }
        // The open device was unplugged: drop the session (a running capture ends with an error from
        // the core and is finalised by it; that ERROR can arrive before or after this list change, so
        // it triggers this too, else a replug of the same device would keep the dead session). After a
        // device-list change a session in ERROR is dropped even if its device is still listed
        // (replugged), so the device is opened afresh.
        let dead = !sessionFailed && sessionState == MARVIN_STATE_ERROR
        if let open = openedDeviceID, !isCapturing,
           dead || !devices.contains(where: { $0.id == open }) {
            closeSession()
            preview.detach()
        }
        // Nothing open (none connected before, or the previous one went away): the core picks (the one
        // used last time if it is free, else the first usable one, and says so).
        if selectedDevice == nil || openedDeviceID == nil {
            selectedDeviceID = pickInitialDevice(preferred: nil)
        }
        openSelectedIfNeeded()
    }

    // MARK: deck

    /// A click on a deck button. Ignored while capturing (the buttons are disabled then).
    func userRequestedDeck(_ cmd: DeckCommand) {
        guard session != nil, !isCapturing else { return }
        if cmd == .eject, Marvin.settingsGet(key: "gui.confirm_eject") != "0" {
            Task { @MainActor in
                let r = await Alerts.shared.askSuppressible(
                    title: "Eject the cassette?",
                    message: "This will attempt to eject the tape. If your deck or camcorder has a manually operated cassette compartment cover, open it first. Not all cameras or decks support this.",
                    buttons: [.init(title: "Eject"), .init(title: "Cancel")],
                    suppressionTitle: "Don't ask again")
                guard r.index == 0 else { return }
                if r.suppressed { _ = Marvin.settingsSet(key: "gui.confirm_eject", value: "0") }
                sendDeck(cmd)
            }
            return
        }
        sendDeck(cmd)
    }

    private func sendDeck(_ cmd: DeckCommand) {
        guard let s = session, !isCapturing else { return }
        report(Marvin.deck(s, cmd.native), "Deck command failed")
    }

    /// A click on the status bar's frame counter.
    func userRequestedCounterReset() {
        guard framesResettable, let s = session else { return }
        report(Marvin.resetCounters(s), "Could not reset the counters")
    }

    /// A click on the status bar's deck item: forget what was learned about how this deck winds.
    func userRequestedDeckLearnedReset() {
        guard deckLearned.resettable, let s = session else { return }
        report(Marvin.resetDeckLearned(s), "Could not reset the deck's parameters")
    }

    /// An item of the playback speed menu.
    func userRequestedDeckSpeed(_ speed: Marvin.DeckSpeed) {
        guard let s = session, !isCapturing else { return }
        report(Marvin.deckSpeed(s, speed.index), "Deck command failed")
    }

    /// The status snapshot's camera_name ("Vendor Model", "" without one), shown before the deck state.
    @ObservationIgnored private var cameraName = ""
    /// The deck tooltip's lines about how the deck winds.
    @ObservationIgnored private var deckLearned: (text: String, resettable: Bool) = ("", false)

    private func applyDeckStatus(_ state: marvin_deck_state_t, busy: Bool) {
        set(\.deckBusy, busy)
        set(\.deckState, state)
        set(\.isRewChecked, state == MARVIN_DECK_REWINDING)
        set(\.isPlayChecked, state == MARVIN_DECK_PLAYING || state == MARVIN_DECK_RECORDING)
        set(\.isStopChecked, state == MARVIN_DECK_STOPPED)
        set(\.isFfChecked, state == MARVIN_DECK_FAST_FORWARD)
        set(\.deckStateText, Marvin.deckStateText(state, camera: cameraName))
        set(\.deckTip, Marvin.deckTip(state, busy: busy) + (deckLearned.text.isEmpty ? "" : "\n\n" + deckLearned.text))
    }

    // MARK: capture

    /// Capture options from the current state; `startDeck` = "Automatic rewind & capture".
    func buildCaptureOpts(startDeck: Bool, rewindFirst: Bool = false) -> marvin_capture_opts_t {
        var o = Marvin.captureOptsDefaults()
        let analog = !isDvInput
        let path = analog ? analogOutputPath : dvOutputPath
        setCString(&o.path, path)
        o.first_number = Marvin.nextFileNumber(path: path)  // every file is "name-NNNN.ext": continue after the highest

        if let f = analogFormat { o.format_analog = f.format }
        if let f = dvSettings.selectedFormat { o.format_dv = f.format }
        if let f = hdvSettings.selectedFormat { o.format_hdv = f.format }

        // The DV input auto-detects DV vs HDV, and a tape can switch between them. Each file gets its own
        // kind's aspect (aspect: analog or the DV tab, aspect_hdv: the HDV tab; Auto where the format stores
        // none) and the name as its title (the core leaves it out of formats that have none). Scene split,
        // the two stops and the error repair come from the tab matching what is arriving right now (nothing
        // yet: the one shown).
        let kind = captureKind
        setCString(&o.title, analog ? analogName : dvName)
        o.aspect = marvin_aspect_t(rawValue: UInt32(clamping: analog ? analogEffectiveAspectIndex : dvSettings.effectiveAspectIndex))
        o.aspect_hdv = marvin_aspect_t(rawValue: UInt32(clamping: hdvSettings.effectiveAspectIndex))
        o.scene_split = !analog && kind.splitChecked && (kind.selectedFormat?.supportsSceneSplit ?? false) ? 1 : 0
        o.idle_stop_minutes = Int32(clamping: Swift.max(0, analog ? analogIdleStopMinutes : kind.idleStopMinutes))
        o.max_duration_minutes = Int32(clamping: Swift.max(0, analog ? analogMaxDurationMinutes : kind.maxDurationMinutes))
        if !analog { kind.applyRepair(to: &o, startDeck: startDeck) }
        o.start_deck = startDeck ? 1 : 0
        o.rewind_first = rewindFirst ? 1 : 0   // "Automatic rewind & capture": start of tape, then play

        // The format settings of the input being captured (DV and HDV share the DV ones); the core ignores
        // those that do not apply to the format, -1 = leave the core's default.
        let deinterlace = formatChoices.deinterlace(analog: analog)
        let quality = formatChoices.quality(analog: analog)
        if deinterlace >= 0 { o.deinterlace = Int32(clamping: deinterlace) }
        if quality >= 0 { o.video_quality = Int32(clamping: quality) }
        o.pcm_audio = Int32(clamping: formatChoices.pcmAudio(for: o.format_hdv))   // -1 = the format's default
        if formatChoices.timecodeTrack >= 0 { o.timecode_track = Int32(clamping: formatChoices.timecodeTrack) }
        return o
    }

    /// StartCaptureAsync minus the dialogs: validates, runs marvin_check_output and returns the plan with the
    /// confirmations to ask (in order), or nil after showing the reason in the info banner.
    func planCapture(playFirst: Bool) -> CapturePlan? {
        let path = isDvInput ? dvOutputPath : analogOutputPath
        if path.trimmingCharacters(in: .whitespaces).isEmpty {
            showInfo("No output file", "Choose where to save the capture first.", .warning)
            return nil
        }
        // marvin_check_output sees only the combined path: a name with a folder or drive in it is caught here
        if let nameError = Marvin.validateOutputName(isDvInput ? dvName : analogName) {
            showInfo("Invalid file name", nameError, .error)
            return nil
        }
        if let lengthError = Marvin.checkTextLengths(path: path, title: isDvInput ? dvName : analogName) {
            showInfo("Invalid file name", lengthError, .error)
            return nil
        }
        // "Automatic rewind & capture" = rewind to the start of the tape, play, record.
        let opts = buildCaptureOpts(startDeck: playFirst, rewindFirst: playFirst)
        guard let s = session else {
            showInfo("Can't capture to this location", Marvin.errorText(MARVIN_ERR_STATE), .error)
            return nil
        }
        let (st, check) = Marvin.checkOutput(s, opts)
        let message = cString(check.message)
        if st == MARVIN_ERR_ARG, !message.isEmpty {
            showInfo("Invalid file name", message, .error)
            return nil
        }
        if st != MARVIN_OK {
            showInfo(st == MARVIN_ERR_CODEC ? "Can't capture in this format" : "Can't capture to this location",
                     message.isEmpty ? Marvin.errorText(st) : message, .error)
            return nil
        }

        var confirmations: [CaptureConfirmation] = []
        let firstPath = cString(check.first_path)
        // everything the core found in one question; a taken name has its own below
        if let q = Marvin.outputQuestion(check) {
            confirmations.append(CaptureConfirmation(title: q.title, message: q.text, primaryButton: "Capture anyway"))
        }
        if check.collision != 0 {
            confirmations.append(CaptureConfirmation(
                title: "Replace existing file?",
                message: "\(firstPath)\n\nalready exists. Do you want to overwrite it?",
                primaryButton: "Overwrite"))
        }
        return CapturePlan(opts: opts, confirmations: confirmations, overwrite: check.collision != 0, inputIndex: inputIndex)
    }

    @discardableResult
    func startCapture(_ o: marvin_capture_opts_t, overwrite: Bool) -> marvin_status_t {
        guard let s = session else { return MARVIN_ERR_STATE }
        let st = Marvin.captureStart(s, o, overwrite: overwrite)
        if st == MARVIN_OK {
            captureStarted()
        }
        report(st, "Could not start the capture")
        return st
    }

    /// True for a moment after an accepted start, until the status shows the capture (or 2 s pass).
    var captureStartPending: Bool {
        guard let t = startRequestedAt else { return false }
        if isCapturing || ProcessInfo.processInfo.systemUptime - t > 2 {
            startRequestedAt = nil
            return false
        }
        return true
    }

    private func captureStarted() {
        startRequestedAt = ProcessInfo.processInfo.systemUptime
        captureEndReported = false
        if infoSeverity == .error { infoOpen = false }   // a stale error must not colour the dock of a running capture
        Notifier.shared.requestAuthorizationIfNeeded()
    }

    /// marvin_capture_stop: the deck is stopped only if the capture started it.
    func stopCapture() {
        guard let s = session else { return }
        report(Marvin.captureStop(s, deck: nil), "Could not stop the capture")
    }

    /// Stops the capture and decides about the tape: true = deck Stop, false = leave it running.
    func stopCapture(stopDeck: Bool) {
        guard let s = session else { return }
        report(Marvin.captureStop(s, deck: stopDeck ? MARVIN_STOP_DECK_YES : MARVIN_STOP_DECK_NO), "Could not stop the capture")
    }

    /// Stops the way the capture was started (manual: tape keeps running; automatic: tape stops too).
    func stopCaptureAsStarted() {
        guard let s = session else { return }
        report(Marvin.captureStop(s, deck: MARVIN_STOP_DECK_AS_STARTED), "Could not stop the capture")
    }

    // MARK: polling

    // The core reports the loudest peak since the previous status read and resets it, so every read
    // (the 200 ms tick and the meter tick) goes through feedMeter; the meter tick publishes the max
    // with a decay.
    private func feedMeter(_ st: marvin_status_snapshot_t) {
        meterAccL = Swift.max(meterAccL, Double(st.audio_peak_db.0))
        meterAccR = Swift.max(meterAccR, Double(st.audio_peak_db.1))
    }

    private static func meterQuant(_ db: Double) -> Double { (db * 2).rounded() / 2 }

    /// Meter timer (~30 Hz): fresh status read, peak with a short decay.
    func updateMeters() {
        guard uiVisible else { return }
        if let s = session, let st = Marvin.status(s) { feedMeter(st) }
        let now = ProcessInfo.processInfo.systemUptime
        let dt = meterLastTick == 0 ? 0 : Swift.min(0.25, now - meterLastTick)
        meterLastTick = now
        let fall = Self.meterDecayDbPerSecond * dt
        let floor = Self.meterFloorDb
        let l = Swift.min(Swift.max(meterAccL, floor), 0)
        let r = Swift.min(Swift.max(meterAccR, floor), 0)
        meterAccL = -.infinity
        meterAccR = -.infinity
        // Quantised to 0.5 dB (the bar is 100 pt for 60 dB, so well under a pixel); the meter views
        // ignore unchanged values.
        let peakL = Self.meterQuant(Swift.max(l, audioPeakLeft - fall)), peakR = Self.meterQuant(Swift.max(r, audioPeakRight - fall))
        audioPeakLeft = peakL
        audioPeakRight = peakR
        // The hold tick follows the true (undecayed) peaks.
        audioHoldLeft = Self.meterQuant(holdLeft.push(l))
        audioHoldRight = Self.meterQuant(holdRight.push(r))
        leftMeter?.set(level: audioPeakLeft, hold: audioHoldLeft)
        rightMeter?.set(level: audioPeakRight, hold: audioHoldRight)
        if now - meterTextTime >= 0.5 {
            meterTextTime = now
            func f(_ db: Double) -> String { db <= Self.meterFloorDb ? "silent" : String(format: "%.0f dBFS", db) }
            let t = "left \(f(audioPeakLeft)), right \(f(audioPeakRight))"
            if t != meterAccessibilityText { meterAccessibilityText = t }
        }
    }

    /// The 200 ms tick: process-wide log lines, status snapshot, session events.
    func tick() {
        // The core logs when the main thread stops coming back here. Not while the window is hidden and
        // idle: App Nap may then hold the timer back on purpose.
        Marvin.uiHeartbeat(uiVisible || isCapturing)
        // The core's own log lines (process-wide, session or not). Only the console sees these: some
        // warnings are routine retries, not worth a banner. The session's events go to both.
        while let pe = Marvin.pollEvent(nil) { ConsoleOutput.write(event: pe) }

        if let s = session {
            hiddenTicks += 1
            if uiVisible || isCapturing || isClosing || captureStartPending || hiddenTicks >= 5 {
                hiddenTicks = 0
                if let st = Marvin.status(s) { applyStatus(st) }
            }
            refreshLiveGain()
            refreshLiveTexts()
            while let s = session, let e = Marvin.pollEvent(s) { handleEvent(e) }
        }
        runPendingScriptIfReady()
        let hasVideo = preview.hasRecentFrame
        if hasVideo != previewHasVideo { previewHasVideo = hasVideo }
        trackPreviewAspect()
        keepAwake.set(isCapturing)
        afterTick?()
        for o in tickObservers { o() }
    }

    private func applyStatus(_ st: marvin_status_snapshot_t) {
        set(\.sessionState, st.state)
        set(\.sessionStateText, Marvin.formatState(st))

        set(\.statusLine, Marvin.formatStatusLine(st))
        let behindHub = openDevice?.isBehindHub ?? false
        let (short, hubReady) = Marvin.formatStatusShort(st, behindHub: behindHub)
        set(\.statusShortText, short)
        let capturingState = Marvin.stateIsCapturing(st.state)
        set(\.statusSubText, capturingState ? sessionStateText : "")
        set(\.savedFilePath, st.state == MARVIN_STATE_READY ? cString(st.saved_file) : "")
        let tip = !statusSubText.isEmpty && statusSubText != statusShortText ? "\(statusSubText)\n\(statusShortText)" : statusShortText
        set(\.statusTip, savedFilePath.isEmpty ? tip : tip + "\nClick to show the file in Finder")
        if hubReady, let hint = openDevice?.hubHint { statusTip = hint }

        let tc = cString(st.timecode)
        set(\.timecode, tc.isEmpty ? "--:--:--:--" : tc)
        if st.input == MARVIN_INPUT_DV {
            set(\.statusTimeText, timecode)
            set(\.statusTimeTip, "Tape timecode")
        } else {
            let total = Int(Swift.max(0, st.elapsed_s))
            set(\.statusTimeText, String(format: "%02d:%02d:%02d", total / 3600, total / 60 % 60, total % 60))
            set(\.statusTimeTip, "Time since capture start")
        }

        set(\.recDateText, st.input == MARVIN_INPUT_DV ? cString(st.rec_datetime) : "")

        set(\.signalLocked, st.signal != 0)
        set(\.signalLockText, signalLocked ? "Receiving" : "No signal")
        set(\.signalTypeText, Marvin.formatSignal(st))
        set(\.signalTip, Marvin.formatSignalTip(st))

        set(\.framesTotalText, Marvin.formatFrames(st))
        let resetHint = Marvin.countersResetHint(state: st.state, signal: signalLocked)
        set(\.framesResettable, !resetHint.isEmpty)
        set(\.framesTip, Marvin.formatFramesDetail(st) + (resetHint.isEmpty ? "" : "\n" + resetHint))
        set(\.sizeText, Marvin.formatSizes(st))

        feedMeter(st)

        set(\.tapePercent, Int(st.tape_percent))
        let is60Hz = st.is_60hz != 0   // the format settings' data-rate line
        for o in allFormatOptions where o.is60Hz != is60Hz { o.is60Hz = is60Hz }
        // The DV / HDV tab follows the stream: when its kind changes, and when it begins to arrive (the
        // other tab may have been opened meanwhile).
        let isDvKind = st.stream_kind == MARVIN_KIND_DV || st.stream_kind == MARVIN_KIND_HDV
        let nowStreaming = isDvInput && st.signal != 0 && isDvKind
        let streamKindChanged = lastStreamKind != st.stream_kind
        if isDvKind && (streamKindChanged || (nowStreaming && !streaming)) {
            set(\.selectedKindTabIndex, st.stream_kind == MARVIN_KIND_HDV ? 1 : 0)
        }
        streaming = nowStreaming
        if streamKindChanged {
            lastStreamKind = st.stream_kind
            applyPreviewAspect()
            pushOutputHint()
        }

        set(\.diskLow, st.disk_low != 0)
        set(\.storageFreeText, Marvin.formatStorageFree(st))
        set(\.storageTip, Marvin.formatStorageDetail(st) + "\n\nClick to open the output folder")
        set(\.hasDiskInfo, st.disk_free_bytes > 0)

        if capturingState {
            // the running capture's own limits and deck mode, from the core: a capture a script
            // started has them too, and an earlier capture's never linger
            set(\.captureWithDeck, st.capture_with_deck != 0)
            activeIdleStopS = st.capture_idle_stop_s
            activeDurationS = st.capture_duration_s
        }
        set(\.isCapturing, capturingState)

        cameraName = cString(st.camera_name)
        deckLearned = Marvin.deckLearned(st)
        applyDeckStatus(st.deck, busy: st.deck_busy != 0)

        // One place says why there is no picture: the core's own sentence (bring-up step,
        // "no camera found", "no signal on the composite input", ...) and whether to say it.
        let box = Marvin.previewMessage(st, hasPicture: previewHasVideo, shown: previewBoxVisible)
        if box.show { set(\.noVideoText, box.text) }
        set(\.previewBoxVisible, box.show)
        set(\.captureInfoText, Marvin.previewCaptureInfo(st))
        set(\.savedFileText, Marvin.formatSavedFile(st))
        let countdown = Marvin.formatStopCountdown(st)
        let counting = !countdown.isEmpty
        if counting {
            set(\.noSignalCountdownText, countdown)
            set(\.noSignalCountdownFraction, activeIdleStopS > 0 ? Swift.min(Swift.max(st.idle_stop_remaining_s / activeIdleStopS, 0), 1) : 0)
        }
        set(\.captureSubtitle, Marvin.formatStopLine(st))
        set(\.noSignalCountdownVisible, counting)
        set(\.progressVisible, st.state == MARVIN_STATE_PREPARING)
        set(\.progressIndeterminate, st.progress_percent < 0)
        set(\.progressValue, Double(Swift.max(0, st.progress_percent)))
        let p = Marvin.statusProgress(st, idleTotalS: activeIdleStopS, durationTotalS: activeDurationS)
        set(\.progressMode, p.mode)
        set(\.progressFraction, p.fraction)

        // Deck buttons have nothing to talk to without a camera (analog inputs report -1).
        set(\.deckAvailable, !isDvInput || st.camera_present != 0)
        set(\.deckCanEject, isDvInput ? st.deck_can_eject : 0)
        set(\.deckSpeedMissing, isDvInput ? st.deck_speed_missing : 0)
        let slow = isDvInput ? st.deck_slow_play : -1
        if dvSettings.deckSlowPlay != slow { dvSettings.deckSlowPlay = slow }
        if dvSettings.deckSpeedMissing != deckSpeedMissing { dvSettings.deckSpeedMissing = deckSpeedMissing }
        set(\.deckSpeedLabels, Marvin.deckSpeedLabels(st))
        let slowLabels = Marvin.slowSpeedLabels(st)
        if dvSettings.slowSpeedLabels != slowLabels { dvSettings.slowSpeedLabels = slowLabels }

        set(\.windowTitle, Marvin.formatWindowTitle(st, deviceName: selectedDevice?.displayName))
    }

    /// Assigns only when the value changed: an @Observable setter notifies even for an equal value, which
    /// would re-run every view reading the property on each 200 ms tick.
    private func set<T: Equatable>(_ kp: ReferenceWritableKeyPath<WindowModel, T>, _ v: T) {
        if self[keyPath: kp] != v { self[keyPath: kp] = v }
    }

    private func handleEvent(_ e: Marvin.Event) {
        // Log lines also arrive through the process-wide queue (drained in tick), which prints them.
        if e.kind != MARVIN_EVT_LOG { ConsoleOutput.write(event: e) }
        switch e.kind {
        case MARVIN_EVT_LOG:
            lastLogLine = e.text
            if e.a >= 3 { showInfo("Error", e.text, .error) }
            else if e.a == 2 { showInfo("Warning", e.text, .warning) }
        case MARVIN_EVT_ERROR:
            showInfo("Error", e.text, .error)
        case MARVIN_EVT_FILE_OPENED:
            lastLogLine = "Writing \(e.text)"
        case MARVIN_EVT_FILE_CLOSED:
            let st = marvin_status_t(rawValue: UInt32(clamping: e.a))
            lastLogLine = st == MARVIN_OK ? "Saved \(e.text)" : "\(e.text) may be incomplete. \(Marvin.errorText(st))"
            if st != MARVIN_OK { showInfo("A file could not be completed", lastLogLine, .error) }
        case MARVIN_EVT_SCENE:
            lastLogLine = "Scene \(e.a)"
        case MARVIN_EVT_RETRY:
            lastLogLine = e.text
        case MARVIN_EVT_DECK:
            applyDeckStatus(marvin_deck_state_t(rawValue: UInt32(clamping: e.a)), busy: deckBusy)
        case MARVIN_EVT_INPUT_FORMAT:
            refreshControls()   // e.g. hue enabled/disabled after a 50/60 Hz change
        case MARVIN_EVT_DEVICES:
            refreshDevices()
        case MARVIN_EVT_CAPTURE_ENDED:
            lastLogLine = e.text   // abnormal: the alert below; the status bar shows it either way
        case MARVIN_EVT_STATE:
            sessionState = marvin_state_t(rawValue: UInt32(clamping: e.a))
            refreshDevices()   // badge: Open / Capturing
            refreshControls()  // e.g. the decoder choice: greyed out only while capturing
            if sessionState == MARVIN_STATE_ERROR {
                // e.g. the device was unplugged during a capture (the core finalised the files and
                // reported the stop): release the dead session if its device is gone. Not inline: this
                // runs while the session's events are being drained.
                DispatchQueue.main.async { [weak self] in MainActor.assumeIsolated { self?.onDevicesChanged(sessionFailed: true) } }
            }
        case MARVIN_EVT_STEP, MARVIN_EVT_MESSAGE:
            lastLogLine = e.text
        case MARVIN_EVT_DONE:
            // a = exit code (docs/cli.md), text = the reason when it is not 0
            if e.a == 0 { showInfo("Done", "The command-line steps finished.", .success) }
            else { showInfo("Command line stopped", e.text.isEmpty ? "Exit code \(e.a)" : e.text, .error) }
        default:
            break
        }
        afterEvent(e)
        onEngineEvent?(EngineEvent(kind: e.kind, a: e.a, text: e.text))
    }

    /// The window-level reactions of MainWindow.VM_EngineEvent, plus the background notifications.
    private func afterEvent(_ e: Marvin.Event) {
        let quiet = isClosing || isFinalizingForClose
        switch e.kind {
        case MARVIN_EVT_DONE:
            scriptRunning = false
            if let script, script.exitWhenDone, !isClosing {
                onExitRequested?(Int32(clamping: e.a))   // --exit-when-done: leave with the script's exit code
            }
        case MARVIN_EVT_CAPTURE_ENDED:
            captureEndReported = true
            let abnormal = Marvin.stopReasonAbnormal(marvin_stop_reason_t(rawValue: UInt32(clamping: e.a)))
            // The core's text covers every kind of end (done, stopped, no video received).
            let ended = session.flatMap { Marvin.captureEndNotification($0) }
            if abnormal {
                // A dialog with how much was captured. A normal end only goes to the status bar. Not
                // while closing or running unattended command-line steps.
                if !quiet && !scriptRunning {
                    onAlert?(ModelAlert(title: "Capture stopped", message: e.text, savedFile: ended?.savedFile ?? ""))
                }
                if isFinalizingForClose && !isClosing { quitEndError = e.text; quitEndFile = ended?.savedFile ?? "" }
            }
            if !quiet {
                if let n = ended {
                    Notifier.shared.postIfInactive(title: n.title, body: n.body, savedFile: n.savedFile)
                }
                onAttention?(abnormal)
            }
        case MARVIN_EVT_NO_VIDEO:
            // A capture that received no video at all (an empty tape): no file was written. A warning
            // banner; a command-line script reports it itself through its exit code (Done).
            if !quiet && !scriptRunning { showInfo("No video received", e.text, .warning) }
        default:
            break
        }
    }

    // MARK: command line

    /// Applies the settings a command line gave before its first action (marvin_script_settings) over the
    /// loaded settings: input, standard, formats, aspect, split, the format settings (deinterlace, quality)
    /// and the analog controls (applied when the device opens, like the saved ones). The title and --keep-raw have no field in this window; the
    /// script's own captures use them.
    func applyScriptSettings(_ l: marvin_script_settings_t) {
        if l.has_input != 0 { inputIndex = usableInput(Int(l.input.rawValue)) }   // an input this build lacks: DV
        if l.has_std != 0 {
            let s = StdItem(std: l.std, name: Marvin.stdName(l.std))
            if !standards.contains(s) { standards.append(s) }   // one the menu does not offer
            selectedStandard = s
        }
        let analog = !isDvInput
        if l.has_format_analog != 0 { selectAnalogFormat(l.format_analog) }
        if l.has_format_dv != 0 { dvSettings.applyFormat(l.format_dv) }
        if l.has_format_hdv != 0 { hdvSettings.applyFormat(l.format_hdv) }
        if l.has_split != 0 {
            dvSettings.splitIntoScenes = l.split != 0
            hdvSettings.splitIntoScenes = l.split != 0
        }
        if l.has_aspect != 0 {
            // --aspect applies to the kinds the chosen input can deliver.
            if analog { analogAspectIndex = Int(l.aspect.rawValue) }
            else {
                dvSettings.aspectIndex = Int(l.aspect.rawValue)
                hdvSettings.aspectIndex = Int(l.aspect.rawValue)
            }
        }
        // --deinterlace and --quality likewise (DV and HDV share theirs).
        if l.has_deinterlace != 0 { formatChoices.setDeinterlace(analog: analog, Int(l.deinterlace)) }
        if l.has_video_quality != 0 { formatChoices.setQuality(analog: analog, Int(l.video_quality)) }
        if l.has_pcm_audio != 0 {
            formatChoices.pcmAudio = Int(l.pcm_audio)
            formatChoices.pcmAudioMkv = Int(l.pcm_audio)
        }
        if l.has_timecode_track != 0 { formatChoices.timecodeTrack = Int(l.timecode_track) }
        for slider in allSliders {
            if let v = l.value(for: slider.control) { saveSetting("gui.control_\(slider.control.rawValue)", String(v)) }
        }
    }

    private func runPendingScriptIfReady() {
        guard pendingScript, let script, let s = session, sessionState == MARVIN_STATE_READY else { return }
        pendingScript = false
        let st = script.run(on: s)
        report(st, "Could not run the command line")
        scriptRunning = st == MARVIN_OK
        // The script's captures end with a notification too (an unattended tape run is the
        // typical case); ask for permission now, as a window-started capture does.
        if scriptRunning { Notifier.shared.requestAuthorizationIfNeeded() }
    }

    // MARK: settings

    // Every option except the app-global ones (last device, mute; the window frame is NSWindow's
    // autosave) is stored per device under the core's "dev_<GUID>." prefix. With no device selected
    // there is no scope: loads give the defaults and nothing is written.

    private func loadSetting(_ key: String, fallback: String = "") -> String {
        settingsScope.map { loadGlobalSetting($0 + key, fallback: fallback) } ?? fallback
    }

    private func loadGlobalSetting(_ key: String, fallback: String = "") -> String {
        Marvin.settingsGet(key: key, fallback: fallback)
    }

    private func saveSetting(_ key: String, _ value: String) {
        if let scope = settingsScope { saveGlobalSetting(scope + key, value) }
    }

    private func saveGlobalSetting(_ key: String, _ value: String) {
        if loading { return }
        Marvin.settingsSet(key: key, value: value)  // best effort
    }

    private func saveKindSettings(_ k: KindSettingsModel) {
        let p = k.settingsPrefix
        if let f = k.selectedFormat { saveSetting("gui.format_\(p)", String(f.format.rawValue)) }
        saveSetting("gui.split_\(p)", k.splitIntoScenes ? "1" : "0")
        saveSetting("gui.retry_\(p)", k.repairOn ? "1" : "0")
        saveSetting("gui.repair_mode_\(p)", String(k.repairMode))
        saveSetting("gui.slow_speed_\(p)", String(k.slowSpeed))
        saveSetting("gui.retry_tries_\(p)", String(k.retryOptions.attempts))
        saveSetting("gui.retry_ignore_\(p)", String(k.retryOptions.ignoreStartSeconds))
        saveSetting("gui.idle_\(p)", String(k.idleStopMinutes))
        saveSetting("gui.duration_\(p)", String(k.maxDurationMinutes))
        saveSetting("gui.aspect_\(p)", String(k.aspectIndex))
    }

    private func loadInt(_ key: String, _ fallback: Int) -> Int { Int(loadSetting(key)) ?? fallback }

    /// App-global (not per-device) settings, read once at startup.
    private func loadGlobalSettings() {
        loading = true
        defer { loading = false }
        isMuted = loadGlobalSetting("gui.muted", fallback: "1") != "0"
        // Developer aid: start unmuted without touching the saved setting (`loading` blocks the save).
        if ProcessInfo.processInfo.environment["MARVIN_UNMUTE"] == "1" { isMuted = false }
    }

    /// Loads the selected device's settings (defaults for a device never seen before).
    private func loadSettings() {
        loading = true
        defer { loading = false }
        refreshInputs()
        inputIndex = usableInput(Swift.min(Swift.max(loadInt("gui.last_input", 0), 0), 2))
        analogAspectIndex = Swift.min(Swift.max(loadInt("gui.aspect_analog", 0), 0), 2)
        let a = loadOutput("analog", defaultName: "analog")
        analogOutputDir = a.dir
        analogName = a.name
        analogIdleStopMinutes = Swift.max(0, loadInt("gui.idle_analog", 5))
        analogMaxDurationMinutes = Swift.max(0, loadInt("gui.duration_analog", 0))
        selectedKindTabIndex = Swift.min(Swift.max(loadInt("gui.last_kind", 0), 0), 1)
        lastStreamKind = selectedKindTabIndex == 1 ? MARVIN_KIND_HDV : MARVIN_KIND_DV
        let std = loadInt("gui.std", Int(MARVIN_STD_AUTO.rawValue))
        selectedStandard = standards.first { Int($0.std.rawValue) == std } ?? standards[0]
        let d = loadOutput("dv", defaultName: "tape")
        dvOutputDir = d.dir
        dvName = d.name

        let fa = loadInt("gui.format_analog", -1)
        if fa >= 0 { selectAnalogFormat(marvin_format_t(rawValue: UInt32(clamping: fa))) }

        // -1 (or missing) = the format's own default (marvin_format_options)
        formatChoices.deinterlaceAnalog = loadInt("gui.deinterlace_analog", -1)
        formatChoices.deinterlaceDv = loadInt("gui.deinterlace_dv", -1)
        formatChoices.qualityAnalog = loadInt("gui.quality_analog", -1)
        formatChoices.qualityDv = loadInt("gui.quality_dv", -1)
        formatChoices.pcmAudio = loadInt("gui.pcm_audio", -1)
        formatChoices.pcmAudioMkv = loadInt("gui.pcm_audio_mkv", -1)
        formatChoices.timecodeTrack = loadInt("gui.timecode_track", -1)

        for k in kindTabs {
            let p = k.settingsPrefix
            let f = loadInt("gui.format_\(p)", -1)
            if f >= 0 { k.applyFormat(marvin_format_t(rawValue: UInt32(clamping: f))) }
            k.splitIntoScenes = loadInt("gui.split_\(p)", 1) != 0
            k.repairOn = loadInt("gui.retry_\(p)", 0) != 0
            k.repairMode = Swift.min(Swift.max(loadInt("gui.repair_mode_\(p)", 0), 0), Marvin.repairModeCount - 1)
            k.slowSpeed = loadInt("gui.slow_speed_\(p)", 0)
            // missing = the core's default (gui.retry_attempts_*, a plain number, was the setting before the "Auto" ones: not read any more)
            let r = k.retryOptions
            r.attempts = loadInt("gui.retry_tries_\(p)", 0)
            r.ignoreStartSeconds = Swift.min(Swift.max(loadInt("gui.retry_ignore_\(p)", r.ignoreStartDefault),
                                                       r.ignoreStartRange.lowerBound),
                                             r.ignoreStartRange.upperBound)
            k.idleStopMinutes = Swift.max(0, loadInt("gui.idle_\(p)", 5))
            k.maxDurationMinutes = Swift.max(0, loadInt("gui.duration_\(p)", 0))
            k.aspectIndex = Swift.min(Swift.max(loadInt("gui.aspect_\(p)", 0), 0), 2)
        }
    }

    /// The directory and name for this device, falling back to the defaults.
    private func loadOutput(_ key: String, defaultName: String) -> (dir: String, name: String) {
        var dir = loadSetting("gui.dir_\(key)")
        var name = loadSetting("gui.name_\(key)")
        if dir.isEmpty { dir = Self.defaultOutputDir() }
        if name.isEmpty { name = defaultName }
        return (dir, name)
    }

    // MARK: paths

    /// ~/Movies, where Windows uses MyVideos.
    static func defaultOutputDir() -> String {
        FileManager.default.urls(for: .moviesDirectory, in: .userDomainMask).first?.path
            ?? (NSHomeDirectory() as NSString).appendingPathComponent("Movies")
    }

    private static func combinePath(_ dir: String, _ name: String) -> String {
        if name.trimmingCharacters(in: .whitespaces).isEmpty { return "" }
        if dir.trimmingCharacters(in: .whitespaces).isEmpty { return name }
        return (dir as NSString).appendingPathComponent(name)
    }
}
