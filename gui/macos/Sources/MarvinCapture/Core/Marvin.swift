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
import CMarvinCore

/// Thin Swift layer over the C API (marvin_api.h). Stateless helpers only; the
/// session/model objects live elsewhere and use these.
enum Marvin {
    /// The API version this app was compiled against.
    static let expectedApiVersion = UInt32(MARVIN_API_VERSION)

    static var apiVersion: UInt32 { marvin_api_version() }
    static var versionString: String { String(cString: marvin_version_string()) }
    static var apiVersionMatches: Bool { apiVersion == expectedApiVersion }

    static func strerror(_ s: marvin_status_t) -> String { String(cString: marvin_strerror(s)) }
    /// The error as whole sentences for the user, with what to do (strerror is for logs and the command line).
    static func errorText(_ s: marvin_status_t) -> String { String(cString: marvin_error_text(s)) }
    /// Tooltip of a DV/HDV capture button.
    static func captureActionHelp(_ a: marvin_capture_action_t) -> String { String(cString: marvin_capture_action_help(a)) }
    /// What to ask before the capture starts (all but a taken name, `collision`); nil for nothing.
    static func outputQuestion(_ check: marvin_output_check_t) -> (title: String, text: String)? {
        var c = check
        var text = ""
        var ask = false
        let title = format { t, tcap in
            text = format { b, bcap in ask = marvin_format_output_question(&c, t, tcap, b, bcap) != 0 }
        }
        return ask ? (title, text) : nil
    }

    /// Where our FPGA images are (dv.rbf, acap.rbf, ...; optional, the core also searches next to itself).
    @discardableResult
    static func setFirmwareDir(_ path: String) -> marvin_status_t { marvin_set_firmware_dir(path) }

    // MARK: settings (section.key; stored by the core, shared with the other front ends)

    static func settingsGet(key: String, fallback: String = "") -> String {
        var buf = [CChar](repeating: 0, count: 2048)
        guard marvin_settings_get(key, &buf, buf.count) == MARVIN_OK else { return fallback }
        return String(cString: buf)
    }

    @discardableResult
    static func settingsSet(key: String, value: String) -> marvin_status_t { marvin_settings_set(key, value) }

    // MARK: text formatting

    /// Calls a `(char *out, size_t cap)` formatting function and returns its text, e.g.
    /// `Marvin.format { out, cap in marvin_format_bytes(n, out, cap) }`. 512 bytes hold every
    /// core text except marvin_format_status_short() (pass a larger capacity there).
    static func format(capacity: Int = 512, _ body: (UnsafeMutablePointer<CChar>, Int) -> Void) -> String {
        var buf = [CChar](repeating: 0, count: capacity)
        buf.withUnsafeMutableBufferPointer { body($0.baseAddress!, capacity) }
        return String(cString: buf)
    }

    // MARK: update check

    /// A newer release, as reported by marvin_update_refresh().
    struct UpdateInfo: Sendable {
        let current: String
        let latest: String
        let downloadURL: String
        let notes: String
        /// The core's ready-made one-liner ("MarvinCapture 1.1 is available (you have 1.0).").
        let summary: String
    }

    /// The app version the core reports (e.g. "1.0").
    static var appVersion: String { String(cString: marvin_app_version()) }

    /// The day the core was built (e.g. "2026-12-23").
    static var appBuildDate: String { String(cString: marvin_app_build_date()) }

    /// What the app is, for the About panel (the core's text, the same in every GUI).
    static var appAbout: String { String(cString: marvin_app_about()) }

    /// Blocking (network, at most once a week: otherwise the core answers from its last check), so run it
    /// off the main thread. nil = no newer version known (or the check is disabled / failed and none was
    /// remembered).
    static func checkForUpdate(timeoutMs: UInt32) -> UpdateInfo? {
        var info = marvin_update_info_t()
        info.size = UInt32(MemoryLayout<marvin_update_info_t>.size)
        guard marvin_update_refresh(&info, timeoutMs) != 0, info.available != 0 else { return nil }
        let summary = format { out, cap in marvin_format_update(&info, out, cap) }
        return UpdateInfo(current: cString(info.current), latest: cString(info.latest),
                          downloadURL: cString(info.download_url), notes: cString(info.notes),
                          summary: summary)
    }

    // MARK: size-versioned structs

    /// A zeroed status snapshot with `size` set, ready for marvin_get_status().
    static func makeStatusSnapshot() -> marvin_status_snapshot_t {
        var s = marvin_status_snapshot_t()
        s.size = UInt32(MemoryLayout<marvin_status_snapshot_t>.size)
        return s
    }

    static func makeDeviceInfo() -> marvin_device_info_t {
        var d = marvin_device_info_t()
        d.size = UInt32(MemoryLayout<marvin_device_info_t>.size)
        return d
    }

    static func makeEvent() -> marvin_event_t {
        var e = marvin_event_t()
        e.size = UInt32(MemoryLayout<marvin_event_t>.size)
        return e
    }

    // MARK: devices

    /// The device list for the main thread: the last one the core's device watcher made
    /// (marvin_devices_list), without waiting for USB. nil while the first list is still being made; the
    /// device watch (`devicesWait`) then reports it. (marvin_enumerate talks to the devices, which the
    /// main thread must not wait for.)
    static func devicesList() -> [marvin_device_info_t]? {
        var capacity = 16
        while true {
            var list = [marvin_device_info_t](repeating: makeDeviceInfo(), count: capacity)
            let total = Int(marvin_devices_list(&list, Int32(capacity)))
            if total < 0 { return nil }
            if total <= capacity { return Array(list.prefix(total)) }
            capacity = total
        }
    }

    /// The short status while no device is open: "Looking for devices…" (-1), "No device connected" (0),
    /// "No device open".
    static func devicesListText(_ count: Int) -> String { String(cString: marvin_devices_list_text(Int32(count))) }

    // MARK: sessions

    /// marvin_session_t is an opaque C struct, so Swift sees it as an OpaquePointer.
    typealias Session = OpaquePointer

    static func open(_ deviceID: String) -> (status: marvin_status_t, session: Session?) {
        var s: Session?
        let st = marvin_open(deviceID, &s)
        return (st, st == MARVIN_OK ? s : nil)
    }

    /// marvin_close_async: the core closes the session on a thread of its own (files finalised, the device let
    /// go); the main thread never waits for it. `closeWait` at the end of the program.
    static func close(_ s: Session) { marvin_close_async(s) }

    /// Waits for the sessions still being closed; returns how many are left.
    @discardableResult
    static func closeWait(timeoutMs: Int) -> Int { Int(marvin_close_wait(Int32(timeoutMs))) }

    @discardableResult
    static func setInput(_ s: Session, _ index: Int) -> marvin_status_t {
        marvin_set_input(s, marvin_input_t(rawValue: UInt32(clamping: index)))
    }

    /// Whether the core offers the analog capture image on this platform (marvin_capture_image_available):
    /// the decoder choice is shown only when araw (the software decoder's image) is.
    static func captureImageAvailable(_ image: marvin_capture_image_t) -> Bool {
        marvin_capture_image_available(image, nil, 0) != 0
    }

    /// Whether this build can bring up input `index` (marvin_input_t order) at all: DV always, the analog
    /// inputs when the core has its analog source (our acap / araw images). `why` is the reason for the
    /// user when not ("" else).
    static func inputAvailable(_ index: Int) -> (ok: Bool, why: String) {
        var ok = false
        let why = format(capacity: 256) { buf, cap in
            ok = marvin_input_available(marvin_input_t(rawValue: UInt32(clamping: index)), buf, cap) != 0
        }
        return (ok, ok ? "" : why)
    }

    static func status(_ s: Session) -> marvin_status_snapshot_t? {
        var st = makeStatusSnapshot()
        return marvin_get_status(s, &st) == MARVIN_OK ? st : nil
    }

    /// The notification for the capture that ended last in this session; nil if none has.
    static func captureEndNotification(_ s: Session) -> (title: String, body: String, savedFile: String)? {
        var st = makeStatusSnapshot()
        guard marvin_get_capture_end_status(s, &st) == MARVIN_OK else { return nil }
        var body = ""
        let title = format { t, tcap in
            body = format { b, bcap in marvin_format_capture_notification(&st, t, tcap, b, bcap) }
        }
        return (title, body, cString(st.saved_file))
    }

    // MARK: analog controls

    static func stdName(_ std: marvin_std_t) -> String { String(cString: marvin_std_name(std)) }

    /// The standards a GUI offers, in display order (Auto first).
    static func stdList() -> [marvin_std_t] {
        var list = [marvin_std_t](repeating: MARVIN_STD_AUTO, count: Int(MARVIN_STD_COUNT.rawValue))
        let n = Int(marvin_std_list(&list, Int32(list.count)))
        return Array(list.prefix(n))
    }

    /// A standard's menu entry with that decoder chosen; not ok: grey it out (the text says why).
    static func stdItem(_ std: marvin_std_t, software: Bool) -> (text: String, ok: Bool) {
        var buf = [CChar](repeating: 0, count: 96)
        let ok = marvin_format_std_item(std, software ? 1 : 0, &buf, buf.count) != 0
        return (String(cString: buf), ok)
    }

    /// A decoder's menu entry with that standard chosen; not ok: grey it out (the text says why).
    static func decoderItem(_ decoder: Int, std: marvin_std_t) -> (text: String, ok: Bool) {
        var buf = [CChar](repeating: 0, count: 96)
        let ok = marvin_format_decoder_item(Int32(decoder), std, &buf, buf.count) != 0
        return (String(cString: buf), ok)
    }

    @discardableResult
    static func setStandard(_ s: Session, _ std: marvin_std_t) -> marvin_status_t { marvin_set_standard(s, std) }

    static func control(_ s: Session, _ c: marvin_control_t) -> marvin_control_info_t? {
        var info = marvin_control_info_t()
        info.size = UInt32(MemoryLayout<marvin_control_info_t>.size)
        return marvin_get_control(s, c, &info) == MARVIN_OK ? info : nil
    }

    /// The control's label, range and default without a session.
    static func controlDefaults(_ c: marvin_control_t) -> marvin_control_info_t? {
        var info = marvin_control_info_t()
        info.size = UInt32(MemoryLayout<marvin_control_info_t>.size)
        return marvin_control_defaults(c, &info) == MARVIN_OK ? info : nil
    }

    /// The other controls to set when the user changes `c` (marvin_control_linked).
    static func controlLinked(_ c: marvin_control_t, _ value: Int) -> [(control: marvin_control_t, value: Int)] {
        var ctl = [marvin_control_t](repeating: MARVIN_CTL_BRIGHTNESS, count: 4)
        var val = [Int32](repeating: 0, count: 4)
        let n = Int(marvin_control_linked(c, Int32(clamping: value), &ctl, &val, 4))
        return (0..<min(n, 4)).map { (ctl[$0], Int(val[$0])) }
    }
    @discardableResult
    static func setControl(_ s: Session, _ c: marvin_control_t, _ value: Int) -> marvin_status_t {
        marvin_set_control(s, c, Int32(clamping: value))
    }

    /// Slider, toggle or choice (no session needed).
    static func controlKind(_ c: marvin_control_t) -> marvin_control_kind_t { marvin_control_kind(c) }
    /// "+1.5 dB", "-2 px", "Wide (1000 kHz)", "On", or the number.
    static func controlValueText(_ c: marvin_control_t, _ value: Int) -> String {
        format(capacity: 64) { marvin_format_control_value(c, Int32(clamping: value), $0, $1) }
    }
    /// What the control does, for a tooltip; "" for none.
    static func controlHelp(_ c: marvin_control_t, software: Bool) -> String {
        String(cString: marvin_control_help(c, software ? 1 : 0))
    }
    static func controlLabel(_ c: marvin_control_t, software: Bool) -> String {
        String(cString: marvin_control_label(c, software ? 1 : 0))
    }

    /// Current measurements for the control's tooltip; "" for none.
    static func controlLiveText(_ s: Session, _ c: marvin_control_t) -> String {
        var buf = [CChar](repeating: 0, count: 160)
        marvin_control_live_text(s, c, &buf, buf.count)
        return String(cString: buf)
    }

    static func setAspect(_ s: Session, _ index: Int) { marvin_set_aspect(s, marvin_aspect_t(rawValue: UInt32(clamping: index))) }

    // MARK: deck

    @discardableResult
    static func deck(_ s: Session, _ cmd: marvin_deck_cmd_t) -> marvin_status_t { marvin_deck(s, cmd) }
    /// "Sony DCR-TRV900 — Stopped"; the state alone without a camera name.
    static func deckStateText(_ d: marvin_deck_state_t, camera: String) -> String {
        format { marvin_format_deck_state(d, camera, $0, $1) }
    }
    /// "Deck: Playing", or "Deck: Playing\nWaiting for the deck to respond" while a command is pending.
    static func deckTip(_ d: marvin_deck_state_t, busy: Bool) -> String {
        format { marvin_format_deck_tip(d, busy ? 1 : 0, $0, $1) }
    }
    /// The deck tooltip's lines about how the deck winds, "" for none; `resettable`: a click may forget them.
    static func deckLearned(_ st: marvin_status_snapshot_t) -> (text: String, resettable: Bool) {
        var resettable = false
        let text = withUnsafePointer(to: st) { p in format { resettable = marvin_format_deck_learned(p, $0, $1) != 0 } }
        return (text, resettable)
    }
    static func deckCmdAllowed(state: marvin_state_t, deckAvailable: Bool, deck: marvin_deck_state_t,
                               cmd: marvin_deck_cmd_t) -> Bool {
        marvin_deck_cmd_allowed(state, deckAvailable ? 1 : 0, deck, cmd) != 0
    }
    /// The Eject button (core rule): shown only for a deck that ejects on command.
    static func deckEjectButton(state: marvin_state_t, deckAvailable: Bool, deck: marvin_deck_state_t,
                                canEject: Int32) -> (shown: Bool, enabled: Bool) {
        var en: Int32 = 0
        let shown = marvin_deck_eject_button(state, deckAvailable ? 1 : 0, deck, canEject, &en) != 0
        return (shown, en != 0)
    }
    /// One item of the playback speed menu; `index` is what `deckSpeed` takes.
    struct DeckSpeed: Identifiable {
        let index: Int32
        let label: String
        let startsGroup: Bool   // a separator goes above it
        var id: Int32 { index }
    }
    /// The playback speed menu's items (the core's table).
    static let deckSpeeds: [DeckSpeed] = (0..<marvin_deck_speed_count()).map {
        DeckSpeed(index: $0, label: String(cString: marvin_deck_speed_label($0)),
                  startsGroup: marvin_deck_speed_starts_group($0) != 0)
    }
    /// Their labels with what is known of the connected deck: "Slow play 1 (fastest, 0.5x)".
    static func deckSpeedLabels(_ st: marvin_status_snapshot_t) -> [String] {
        withUnsafePointer(to: st) { p in
            (0..<marvin_deck_speed_count()).map { i in format { marvin_format_deck_speed_label(p, i, $0, $1) } }
        }
    }
    static func deckSpeed(_ s: Session, _ index: Int32) -> marvin_status_t { marvin_deck_speed(s, index) }
    /// The playback speed button (core rule).
    static func deckSpeedButton(state: marvin_state_t, deckAvailable: Bool, deck: marvin_deck_state_t) -> Bool {
        marvin_deck_speed_button(state, deckAvailable ? 1 : 0, deck) != 0
    }
    /// An item of its menu (core rule); missing: the status' deck_speed_missing.
    static func deckSpeedAllowed(state: marvin_state_t, deckAvailable: Bool, deck: marvin_deck_state_t,
                                 missing: UInt32, index: Int32) -> Bool {
        marvin_deck_speed_allowed(state, deckAvailable ? 1 : 0, deck, missing, index) != 0
    }
    static func captureActionAllowed(state: marvin_state_t, deckAvailable: Bool,
                                     action: marvin_capture_action_t) -> Bool {
        marvin_capture_action_allowed(state, deckAvailable ? 1 : 0, action) != 0
    }
    /// DV/HDV Manual capture start: READY and video arriving (core rule).
    static func manualCaptureAllowed(state: marvin_state_t, deckAvailable: Bool, deck: marvin_deck_state_t,
                                     signal: Bool) -> Bool {
        marvin_manual_capture_allowed(state, deckAvailable ? 1 : 0, deck, signal ? 1 : 0) != 0
    }
    /// Why Manual capture is disabled ("No incoming video signal"), "" when it is not.
    static func manualCaptureBlockText(deckAvailable: Bool, deck: marvin_deck_state_t, signal: Bool) -> String {
        String(cString: marvin_manual_capture_block_text(deckAvailable ? 1 : 0, deck, signal ? 1 : 0))
    }
    static func stateIsCapturing(_ s: marvin_state_t) -> Bool { marvin_state_is_capturing(s) != 0 }
    static func stopReasonAbnormal(_ r: marvin_stop_reason_t) -> Bool { marvin_stop_reason_abnormal(r) != 0 }

    // MARK: formats and capture

    static func formats(_ kind: marvin_kind_t) -> [marvin_format_info_t] {
        var list = [marvin_format_info_t](repeating: {
            var f = marvin_format_info_t()
            f.size = UInt32(MemoryLayout<marvin_format_info_t>.size)
            return f
        }(), count: 16)
        let n = Int(marvin_formats(kind, &list, Int32(list.count)))
        return Array(list.prefix(max(0, min(n, list.count))))
    }

    /// Opens each H.264 / HEVC encoder once (blocking, typically 50-300 ms each; cached) and returns the
    /// MARVIN_ENC_* mask of those that opened. Call it off the main thread at startup: the first `formats`
    /// call of the analog or DV kind otherwise runs it on its caller's thread.
    @discardableResult
    static func encodersProbe() -> Int { Int(marvin_encoders_probe()) }

    /// Which format settings apply to `f`, with the core's labels, ranges and help texts; nil on error.
    static func formatOptions(_ f: marvin_format_t) -> marvin_format_options_t? {
        var o = marvin_format_options_t()
        o.size = UInt32(MemoryLayout<marvin_format_options_t>.size)
        return marvin_format_options(f, &o) == MARVIN_OK ? o : nil
    }

    /// The paragraph to show when format `f` is picked (the H.264 / HEVC formats are lossy), or "".
    static func formatWarning(_ f: marvin_format_t) -> String { format { marvin_format_warning(f, $0, $1) } }

    /// Help text of a "name and title" field: which of the selected formats store the title and which have
    /// none. `input` MARVIN_INPUT_DV: the DV input's field (`f` the DV format, `hdv` the HDV one); an analog
    /// input: the analog field (`hdv` ignored). nil = a list that is still empty.
    static func formatTitleHelp(input: marvin_input_t, _ f: marvin_format_t?, hdv: marvin_format_t?) -> String {
        format { marvin_format_title_help(input, f ?? MARVIN_FMT_COUNT, hdv ?? MARVIN_FMT_COUNT, $0, $1) }
    }

    /// Help text of format `f`'s aspect picker: what it does, or (a format that stores no aspect) why it is
    /// disabled and which formats store one.
    static func formatAspectHelp(_ f: marvin_format_t) -> String { format { marvin_format_aspect_help(f, $0, $1) } }

    /// Tooltip of a kind's format picker (AVI / MOV need a clean finish; HDV: MOV / MKV are not truly lossless), or "".
    static func formatKindHelp(_ kind: marvin_kind_t) -> String { format(capacity: 1024) { marvin_format_kind_help(kind, $0, $1) } }

    /// Help text of the "split into scenes" toggle for format `f`: what it does, or why it is always on.
    static func formatSceneSplitHelp(_ f: marvin_format_t) -> String { format { marvin_format_scene_split_help(f, $0, $1) } }

    /// "About 2.9 GB per hour (6.4 Mbit/s)" for one quality setting of an H.264 / HEVC format, else "".
    static func formatQualityHint(_ f: marvin_format_t, quality: Int, deinterlace: Int, is60Hz: Bool) -> String {
        format { marvin_format_quality_hint(f, Int32(clamping: quality), Int32(clamping: deinterlace), is60Hz ? 1 : 0, $0, $1) }
    }

    static func captureOptsDefaults() -> marvin_capture_opts_t {
        var o = marvin_capture_opts_t()
        marvin_capture_opts_defaults(&o)
        return o
    }

    /// Range and default of a retry setting: 0 attempts, 1 window seconds, 2 preroll seconds,
    /// 8 seconds at the start whose damage is ignored.
    static func retrySettingRange(_ which: Int) -> (min: Int, max: Int, def: Int) {
        var lo: Int32 = 0, hi: Int32 = 0, def: Int32 = 0
        marvin_retry_setting_range(Int32(which), &lo, &hi, &def)
        return (Int(lo), Int(hi), Int(def))
    }

    // "Attempts per section": items, labels and values (retry_attempts, and the setting) are the core's.
    static let retryAttemptsCount = Int(marvin_retry_attempts_count())
    static func retryAttemptsLabel(_ item: Int) -> String { string(marvin_retry_attempts_label(Int32(item))) }
    static func retryAttemptsValue(_ item: Int) -> Int { Int(marvin_retry_attempts_value(Int32(item))) }
    /// The item of a value; the default's for 0 or one there is no item for.
    static func retryAttemptsItem(_ value: Int) -> Int { Int(marvin_retry_attempts_item(Int32(clamping: value))) }

    // The error repair modes (marvin_repair_mode_t) and the speeds for slow play: items, texts and rules are
    // the core's. deck: the status' deck_slow_play.
    static let repairModeCount = Int(MARVIN_REPAIR_COUNT.rawValue)
    static func repairModeLabel(_ mode: Int) -> String { string(marvin_repair_mode_label(Int32(mode))) }
    static func repairModeText(kind: marvin_kind_t, _ mode: Int) -> String { string(marvin_repair_mode_text(kind, Int32(mode))) }
    /// Why only one mode can be chosen (HDV, a deck without slow play), else "".
    static func repairModeNote(kind: marvin_kind_t, deck: Int32) -> String { string(marvin_repair_mode_note(kind, deck)) }
    static func repairModeAllowed(kind: marvin_kind_t, _ mode: Int, deck: Int32) -> Bool {
        marvin_repair_mode_allowed(kind, Int32(mode), deck) != 0
    }
    /// The mode in effect for the one chosen.
    static func repairModeEffective(kind: marvin_kind_t, _ mode: Int, deck: Int32) -> Int {
        Int(marvin_repair_mode_effective(kind, Int32(mode), deck))
    }
    static func repairModeRetries(_ mode: Int) -> Bool { marvin_repair_mode_retries(Int32(mode)) != 0 }
    static func repairModeSlow(_ mode: Int) -> Bool { marvin_repair_mode_slow(Int32(mode)) != 0 }
    static func repairModeSlowTape(_ mode: Int) -> Bool { marvin_repair_mode_slow_tape(Int32(mode)) != 0 }

    static let slowSpeedCount = Int(marvin_slow_speed_count())
    static func slowSpeedLabel(_ item: Int) -> String { string(marvin_slow_speed_label(Int32(item))) }
    /// The items of "Speed to use for slow play", with what is known of the connected deck.
    static func slowSpeedLabels(_ st: marvin_status_snapshot_t) -> [String] {
        withUnsafePointer(to: st) { p in
            (0..<slowSpeedCount).map { i in format { marvin_format_slow_speed_label(p, Int32(i), $0, $1) } }
        }
    }
    static func slowSpeedText(_ item: Int) -> String { string(marvin_slow_speed_text(Int32(item))) }
    static func slowSpeedValue(_ item: Int) -> Int { Int(marvin_slow_speed_value(Int32(item))) }
    static func slowSpeedItem(_ value: Int) -> Int { Int(marvin_slow_speed_item(Int32(clamping: value))) }
    /// missing: the status' deck_speed_missing.
    static func slowSpeedAllowed(_ item: Int, missing: UInt32) -> Bool { marvin_slow_speed_allowed(Int32(item), missing) != 0 }

    private static func string(_ p: UnsafePointer<CChar>?) -> String { p.map { String(cString: $0) } ?? "" }

    /// The label of "Stop after" (0) or "Stop no signal" (1): the minutes are tape time in slow motion.
    static func stopMinutesLabel(_ which: Int, slowPlay: Bool) -> String {
        guard let p = marvin_stop_minutes_label(Int32(which), slowPlay ? 1 : 0) else { return "" }
        return String(cString: p)
    }

    /// The core's help text of a retry setting (0-2 as above, 3 the trigger, 8 the ignored damage; marvin_api.h).
    static func retrySettingHelp(_ which: Int) -> String {
        guard let p = marvin_retry_setting_help(Int32(which)) else { return "" }
        return String(cString: p)
    }

    static func nextFileNumber(path: String) -> UInt32 { marvin_next_file_number(path) }

    /// The core's check of a typed file name (no folder, no drive): nil if usable, else the reason to show.
    static func validateOutputName(_ name: String) -> String? {
        var buf = [CChar](repeating: 0, count: 256)
        if marvin_validate_output_name(name, &buf, buf.count) != 0 { return nil }
        return String(cString: buf)
    }

    /// The core's check that path and title fit the fixed option fields (they cut silently): nil if they fit,
    /// else the reason to show. Call with the strings, not with a filled capture options struct.
    static func checkTextLengths(path: String, title: String) -> String? {
        var buf = [CChar](repeating: 0, count: 256)
        if marvin_check_text_lengths(path, title, &buf, buf.count) != 0 { return nil }
        return String(cString: buf)
    }

    static func checkOutput(_ s: Session, _ o: marvin_capture_opts_t) -> (status: marvin_status_t, check: marvin_output_check_t) {
        var check = marvin_output_check_t()
        check.size = UInt32(MemoryLayout<marvin_output_check_t>.size)
        var opts = o
        return (marvin_check_output(s, &opts, &check), check)
    }

    @discardableResult
    static func setOutputHint(_ s: Session, _ o: marvin_capture_opts_t) -> marvin_status_t {
        var opts = o
        return marvin_set_output_hint(s, &opts)
    }

    /// Zeroes the frame counters; only while READY with no video coming in.
    static func resetCounters(_ s: Session) -> marvin_status_t { marvin_reset_counters(s) }
    /// Forgets what was learned about how the connected deck winds; only while `deckLearned` says so.
    static func resetDeckLearned(_ s: Session) -> marvin_status_t { marvin_reset_deck_learned(s) }
    /// "Click to reset the counters" while `resetCounters` is allowed, else "".
    static func countersResetHint(state: marvin_state_t, signal: Bool) -> String {
        String(cString: marvin_counters_reset_hint(state, signal ? 1 : 0))
    }

    static func captureStart(_ s: Session, _ o: marvin_capture_opts_t, overwrite: Bool) -> marvin_status_t {
        var opts = o
        return marvin_capture_start(s, &opts, overwrite ? 1 : 0)
    }

    static func captureStop(_ s: Session, deck: marvin_stop_deck_t?) -> marvin_status_t {
        guard let deck else { return marvin_capture_stop(s) }
        return marvin_capture_stop_ex(s, deck)
    }

    // MARK: status text (all from the core)

    private static func withStatus<R>(_ st: marvin_status_snapshot_t, _ body: (UnsafePointer<marvin_status_snapshot_t>) -> R) -> R {
        withUnsafePointer(to: st, body)
    }

    static func formatState(_ st: marvin_status_snapshot_t) -> String {
        withStatus(st) { p in format { marvin_format_state(p, $0, $1) } }
    }
    static func formatStatusLine(_ st: marvin_status_snapshot_t) -> String {
        withStatus(st) { p in format { marvin_format_status_line(p, $0, $1) } }
    }
    /// `behindHub` = the open device's hub_depth > 0. `hubReady` true: READY text for a hub; the tooltip is usbHubHint().
    static func formatStatusShort(_ st: marvin_status_snapshot_t, behindHub: Bool) -> (text: String, hubReady: Bool) {
        var ready = false
        let text = withStatus(st) { p in
            format(capacity: Int(MARVIN_PATH_MAX) + 128) { out, cap in
                ready = marvin_format_status_short(p, behindHub ? 1 : 0, out, cap) != 0
            }
        }
        return (text, ready)
    }
    static func formatSignal(_ st: marvin_status_snapshot_t) -> String {
        withStatus(st) { p in format { marvin_format_signal(p, $0, $1) } }
    }
    /// Whether the message box over the preview shows, and its text (marvin_preview_message: the core
    /// decides, with the box's last state so it does not flash during a device or input switch).
    static func previewMessage(_ st: marvin_status_snapshot_t, hasPicture: Bool, shown: Bool) -> (show: Bool, text: String) {
        var show = false
        let text = withStatus(st) { p in
            format { show = marvin_preview_message(p, hasPicture ? 1 : 0, shown ? 1 : 0, $0, $1) != 0 }
        }
        return (show, text)
    }
    /// The last capture's counts below that box's text; "" when there is nothing to show.
    static func previewCaptureInfo(_ st: marvin_status_snapshot_t) -> String {
        withStatus(st) { p in format(capacity: Int(MARVIN_FRAMES_DETAIL_MAX)) { _ = marvin_preview_capture_info(p, $0, $1) } }
    }
    /// "Saved tape-0001.avi" after a capture, "" when there is no saved file.
    static func formatSavedFile(_ st: marvin_status_snapshot_t) -> String {
        withStatus(st) { p in format { _ = marvin_format_saved_file(p, $0, $1) } }
    }
    /// "Receiving DV · PAL", "No signal from the camera or deck".
    static func formatSignalTip(_ st: marvin_status_snapshot_t) -> String {
        withStatus(st) { p in format { marvin_format_signal_tip(p, $0, $1) } }
    }
    static func formatFrames(_ st: marvin_status_snapshot_t) -> String {
        withStatus(st) { p in format { marvin_format_frames(p, $0, $1) } }
    }
    static func formatFramesDetail(_ st: marvin_status_snapshot_t) -> String {
        withStatus(st) { p in format(capacity: Int(MARVIN_FRAMES_DETAIL_MAX)) { marvin_format_frames_detail(p, $0, $1) } }
    }
    static func formatSizes(_ st: marvin_status_snapshot_t) -> String {
        withStatus(st) { p in format { marvin_format_sizes(p, $0, $1) } }
    }
    static func formatStorageFree(_ st: marvin_status_snapshot_t) -> String {
        withStatus(st) { p in format { marvin_format_storage_free(p, $0, $1) } }
    }
    static func formatStorageDetail(_ st: marvin_status_snapshot_t) -> String {
        withStatus(st) { p in format { marvin_format_storage_detail(p, $0, $1) } }
    }
    /// deviceName nil when no unit is selected.
    static func formatWindowTitle(_ st: marvin_status_snapshot_t, deviceName: String?) -> String {
        withStatus(st) { p in format { marvin_format_window_title(p, deviceName, $0, $1) } }
    }
    /// "Stopping capture in 1m30s" while the no-signal countdown runs, else "".
    static func formatStopCountdown(_ st: marvin_status_snapshot_t) -> String {
        withStatus(st) { p in format { _ = marvin_format_stop_countdown(p, $0, $1) } }
    }
    /// The line under the stop button: "Stopping in 12m30s", or "".
    static func formatStopLine(_ st: marvin_status_snapshot_t) -> String {
        withStatus(st) { p in format { _ = marvin_format_stop_line(p, $0, $1) } }
    }
    /// The tooltip of "Stop after" (0) or "Stop no signal" (1).
    static func stopMinutesHelp(_ which: Int, analog: Bool) -> String {
        String(cString: marvin_stop_minutes_help(Int32(which), analog ? 1 : 0))
    }
    /// What a dock / taskbar progress indicator shows (mode and 0...1 fraction).
    static func statusProgress(_ st: marvin_status_snapshot_t, idleTotalS: Double,
                               durationTotalS: Double) -> (mode: marvin_progress_mode_t, fraction: Double) {
        var fraction = 0.0
        let mode = withStatus(st) { marvin_status_progress($0, idleTotalS, durationTotalS, &fraction) }
        return (mode, fraction)
    }

    // MARK: devices

    static func noDevicesHint() -> String { String(cString: marvin_no_devices_hint()) }
    static func usbHubHint() -> String { String(cString: marvin_usb_hub_hint()) }

    static func deviceDisplayName(_ d: marvin_device_info_t) -> String {
        withUnsafePointer(to: d) { p in format { marvin_device_display_name(p, $0, $1) } }
    }
    static func deviceStatusText(_ d: marvin_device_info_t, capturingHere: Bool) -> String {
        withUnsafePointer(to: d) { p in format { marvin_device_status_text(p, capturingHere ? 1 : 0, $0, $1) } }
    }
    /// Tooltip for a device that cannot be picked, nil for one that can.
    static func deviceUnavailableReason(_ d: marvin_device_info_t) -> String? {
        var unavailable = false
        let t = withUnsafePointer(to: d) { p in format { unavailable = marvin_device_unavailable_reason(p, $0, $1) != 0 } }
        return unavailable ? t : nil
    }
    /// The sentence for a failed attempt to open such a device, nil for one that can be opened.
    static func deviceOpenProblem(_ d: marvin_device_info_t) -> String? {
        var problem = false
        let t = withUnsafePointer(to: d) { p in format { problem = marvin_device_open_problem(p, $0, $1) != 0 } }
        return problem ? t : nil
    }

    /// The text after the device's name in lists: its label, else the serial as on the box label
    /// (marvin_format_serial, "61702907"), else the id.
    static func deviceLabel(serial: String, id: String) -> String { format { marvin_device_label(serial, id, $0, $1) } }
    /// What the device shows without a label.
    static func deviceLabelDefault(serial: String, id: String) -> String {
        format { marvin_device_label_default(serial, id, $0, $1) }
    }
    /// Stores the label (cleaned by the core; "" or the serial removes it).
    @discardableResult
    static func setDeviceLabel(serial: String, id: String, _ label: String) -> marvin_status_t {
        marvin_device_label_set(serial, id, label)
    }
    static var deviceLabelMax: Int { Int(MARVIN_DEVICE_LABEL_MAX) }

    /// The device to open while none is open (marvin_device_pick_initial): --device, else the one used last
    /// time, else the first usable one. Index into `devs` or -1, and the core's note when that is not the
    /// device asked for / used last time ("" otherwise).
    static func devicePickInitial(_ devs: [marvin_device_info_t], wanted: String?, remembered: String?) -> (index: Int, note: String) {
        var index: Int32 = -1
        let note = devs.withUnsafeBufferPointer { p in
            format(capacity: 1024) { buf, cap in
                index = marvin_device_pick_initial(p.baseAddress, Int32(p.count), wanted, remembered, buf, cap)
            }
        }
        return (Int(index), note)
    }
    /// What to store as gui.last_device for this device ("" = store nothing).
    static func deviceRememberValue(_ d: marvin_device_info_t) -> String {
        withUnsafePointer(to: d) { p in format { marvin_device_remember_value(p, $0, $1) } }
    }
    static func deviceRecentAdd(_ d: marvin_device_info_t) {
        withUnsafePointer(to: d) { marvin_device_recent_add($0) }
    }
    /// The recent devices, newest first (value for --device, menu text); empty with fewer than two.
    static func deviceRecents() -> [(value: String, text: String)] {
        var out: [(value: String, text: String)] = []
        var value = [CChar](repeating: 0, count: 128)
        var text = [CChar](repeating: 0, count: 384)
        while marvin_device_recent(Int32(out.count), &value, value.count, &text, text.count) != 0 {
            out.append((String(cString: value), String(cString: text)))
        }
        return out
    }
    static func deviceRecentHeading() -> String { String(cString: marvin_device_recent_heading()) }
    static func deviceLabelTitle() -> String { String(cString: marvin_device_label_title()) }
    static func deviceLabelHelp() -> String { String(cString: marvin_device_label_help()) }
    static func deviceLabelResetHelp() -> String { String(cString: marvin_device_label_reset_help()) }

    static func setReplayFile(_ path: String?) { marvin_set_replay_file(path) }
    static func devicesWait(timeoutMs: Int) -> Int { Int(marvin_devices_wait(Int32(timeoutMs))) }
    static func devicesWake() { marvin_devices_wake() }

    // MARK: events, log, monitor

    /// One marvin_event_t, copied out.
    struct Event {
        var kind: marvin_event_kind_t
        var a: Int
        var text: String
    }

    /// Next pending event of the session (nil = process-wide log events), or nil if none.
    static func pollEvent(_ s: Session?) -> Event? {
        var e = makeEvent()
        guard marvin_poll_event(s, &e) != 0 else { return nil }
        return Event(kind: e.kind, a: Int(e.a), text: cString(e.text))
    }

    /// The event as a log line ("Deck: Playing", marvin_format_event), or nil if it needs none.
    static func formatEvent(_ event: Event) -> String? {
        var e = makeEvent()
        e.kind = event.kind
        e.a = Int32(event.a)
        setCString(&e.text, event.text)
        var buf = [CChar](repeating: 0, count: Int(MARVIN_PATH_MAX) + 128)  // MARVIN_EVENT_LINE_MAX
        return marvin_format_event(&e, &buf, buf.count) != 0 ? String(cString: buf) : nil
    }

    static func setLogLevel(_ level: Int) { marvin_set_log_level(Int32(level)) }

    /// Starts the core's log file in the per-user temporary directory (macOS deletes old files there; the
    /// core deletes ours after 7 days). Its path, or nil.
    static func logFileStart() -> String? {
        var buf = [CChar](repeating: 0, count: 1024)
        guard marvin_log_file_start(nil, "MarvinCapture", &buf, buf.count) == MARVIN_OK else { return nil }
        return String(cString: buf)
    }
    /// A line of ours (not a core log line) for the log file.
    static func logFileWrite(_ line: String) { marvin_log_file_write(line) }
    /// The open log file's path (marvin_log_file_path), or nil when there is none.
    static func logFilePath() -> String? {
        var buf = [CChar](repeating: 0, count: 2048)
        guard marvin_log_file_path(&buf, buf.count) == MARVIN_OK else { return nil }
        return String(cString: buf)
    }
    /// From the main thread's status timer: the core logs when the main thread stops coming back.
    static func uiHeartbeat(_ alive: Bool) { marvin_ui_heartbeat(alive ? 1 : 0) }
    static func monitorEnable(_ s: Session, _ on: Bool) { marvin_monitor_enable(s, on ? 1 : 0) }

    // MARK: per-device settings

    /// "dev_<GUID>." (the core's rule), or nil if it cannot be built.
    static func deviceSettingsPrefix(serial: String, id: String) -> String? {
        var buf = [CChar](repeating: 0, count: 256)
        return marvin_device_settings_key(serial, id, nil, &buf, buf.count) == MARVIN_OK ? String(cString: buf) : nil
    }

    // MARK: command line

    /// A parsed command line (marvin_script_t); frees itself.
    final class Script {
        fileprivate let raw: OpaquePointer
        fileprivate init(_ raw: OpaquePointer) { self.raw = raw }
        deinit { marvin_script_free(raw) }

        var helpRequested: Bool { marvin_script_help_requested(raw) != 0 }
        /// -d / --device value, "" when none was given.
        var device: String { marvin_script_device(raw).map { String(cString: $0) } ?? "" }
        var debug: Bool { marvin_script_debug(raw) != 0 }
        var exitWhenDone: Bool { marvin_script_exit_when_done(raw) != 0 }
        var needsSession: Bool { marvin_script_needs_session(raw) != 0 }

        func settings() -> marvin_script_settings_t {
            var s = marvin_script_settings_t()
            s.size = UInt32(MemoryLayout<marvin_script_settings_t>.size)
            _ = marvin_script_settings(raw, &s)
            return s
        }

        func run(on session: Session) -> marvin_status_t { marvin_script_run(session, raw) }
    }

    /// Parses argv WITHOUT the program name (at least one argument).
    static func parseScript(_ args: [String]) -> (status: marvin_status_t, script: Script?, error: String) {
        guard !args.isEmpty else { return (MARVIN_ERR_ARG, nil, "") }
        var cstrs: [UnsafePointer<CChar>?] = args.map { UnsafePointer(strdup($0)) }
        defer { for p in cstrs { free(UnsafeMutablePointer(mutating: p)) } }
        var out: OpaquePointer?
        var err = [CChar](repeating: 0, count: 512)
        let st = marvin_script_parse(Int32(args.count), &cstrs, &out, &err, err.count)
        guard st == MARVIN_OK, let out else { return (st, nil, String(cString: err)) }
        return (st, Script(out), "")
    }

    /// The full help text (docs/cli.md).
    static func scriptHelp() -> String { String(cString: marvin_script_help()) }

    /// Letterbox helper: the largest rectangle of display aspect `dar` inside w x h (the core's rule,
    /// so the preview frame and the renderer agree). Returns its size.
    static func fitRect(darNum: Int, darDen: Int, width: Int, height: Int) -> (width: Int, height: Int) {
        var x: Int32 = 0, y: Int32 = 0, rw: Int32 = 0, rh: Int32 = 0
        marvin_fit_rect(Int32(clamping: darNum), Int32(clamping: darDen), Int32(clamping: width), Int32(clamping: height),
                        &x, &y, &rw, &rh)
        return (Int(rw), Int(rh))
    }
}

extension marvin_script_settings_t {
    /// The value the command line gave for control `c` (units of marvin_set_control), or nil.
    func value(for c: marvin_control_t) -> Int? {
        guard controls_set & (1 << c.rawValue) != 0 else { return nil }
        // every control is in the controls array (appended to the struct)
        if c.rawValue < 32 {
            var all = controls
            return Int(withUnsafeBytes(of: &all) { $0.load(fromByteOffset: Int(c.rawValue) * 4, as: Int32.self) })
        }
        switch c {
        case MARVIN_CTL_BRIGHTNESS: return Int(control_brightness)
        case MARVIN_CTL_CONTRAST: return Int(control_contrast)
        case MARVIN_CTL_SATURATION: return Int(control_saturation)
        case MARVIN_CTL_HUE: return Int(control_hue)
        case MARVIN_CTL_SHARPNESS: return Int(control_sharpness)
        case MARVIN_CTL_AUDIO_GAIN: return Int(control_audio_gain)
        default: return nil
        }
    }
}

extension marvin_device_info_t {
    var idString: String { cString(id) }
    var nameString: String { cString(name) }
    var serialString: String { cString(serial) }
}
