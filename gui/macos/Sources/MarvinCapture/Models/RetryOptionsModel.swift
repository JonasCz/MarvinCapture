import Foundation
import Observation
import CMarvinCore

/// The retry of bad sections, in the error repair settings of a tab (DV and HDV have their own):
/// attempts per section and the seconds at the start of a capture whose damage is not re-read.
/// Everything else (how far and how to wind back, the preroll, where held tape is kept, what damage counts)
/// is automatic in the core; the CLI can still set it. Ranges, defaults and help texts come from the core
/// (marvin_retry_setting_range / _help); stored per device by WindowModel (gui.retry_tries_dv,
/// gui.retry_ignore_dv, the same with _hdv). Port of RetryOptionsViewModel (Windows).
@MainActor @Observable
final class RetryOptionsModel {
    enum Field { case attempts, ignoreStart }

    /// Called after a value changed (the window model saves it).
    @ObservationIgnored var onChanged: ((Field) -> Void)?

    let ignoreStartRange: ClosedRange<Int>
    let ignoreStartDefault: Int

    /// The item of "Attempts per section" (Marvin.retryAttemptsLabel).
    var attemptsIndex: Int { didSet { if attemptsIndex != oldValue { onChanged?(.attempts) } } }
    /// Its value: what is stored and goes into the capture options.
    var attempts: Int {
        get { Marvin.retryAttemptsValue(attemptsIndex) }
        set { attemptsIndex = Marvin.retryAttemptsItem(newValue) }
    }
    /// Damage in the first this many seconds of a capture is not re-read (0 = off).
    var ignoreStartSeconds = 0 { didSet { if ignoreStartSeconds != oldValue { onChanged?(.ignoreStart) } } }
    /// False while capturing: the settings apply at capture start.
    var isEditable = true

    init() {
        let ig = Marvin.retrySettingRange(8)
        ignoreStartRange = ig.min...ig.max
        attemptsIndex = Marvin.retryAttemptsItem(0)
        ignoreStartDefault = ig.def
        ignoreStartSeconds = ig.def
    }

    var attemptsHelp: String { Marvin.retrySettingHelp(0) }
    var ignoreStartHelp: String { Marvin.retrySettingHelp(8) }

    /// Into the capture options (the core clamps what is out of range; 0 = automatic).
    func apply(to o: inout marvin_capture_opts_t) {
        o.retry_attempts = Int32(clamping: attempts)
        o.retry_ignore_s = Int32(clamping: ignoreStartSeconds)
        o.retry_window_s = 0
        o.retry_preroll_s = 0
        o.retry_trigger = Int32(MARVIN_RETRY_ON_ANY_DAMAGE.rawValue)
        o.retry_mode = Int32(MARVIN_RETRY_AUTO.rawValue)
        o.retry_wind = Int32(MARVIN_RETRY_BACK_AUTO.rawValue)
        o.retry_storage = Int32(MARVIN_RETRY_STORAGE_AUTO.rawValue)
    }
}
