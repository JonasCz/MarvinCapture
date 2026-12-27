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
import UserNotifications

/// User notifications for a capture that ended while the app is in the background (a user waiting
/// for a tape wants to know). Authorization is requested lazily, at the first capture start.
/// UNUserNotificationCenter needs a real bundle: run as a bare binary from .build it does nothing.
@MainActor
final class Notifier {
    static let shared = Notifier()

    private static let savedCategory = "capture-saved", showAction = "show-in-finder", fileKey = "file"

    private var requested = false
    private let clicks = NotificationClicks()
    private var available: Bool { Bundle.main.bundleIdentifier != nil }

    /// The "Show in Finder" button of a notification with a saved file. At launch: a click on a notification
    /// left from before the app was quit starts it again and is delivered then.
    func registerActions() {
        guard available else { return }
        let show = UNNotificationAction(identifier: Self.showAction, title: "Show in Finder", options: [])
        UNUserNotificationCenter.current().setNotificationCategories(
            [UNNotificationCategory(identifier: Self.savedCategory, actions: [show], intentIdentifiers: [], options: [])])
        UNUserNotificationCenter.current().delegate = clicks
    }

    /// Asks for .alert and .sound once; call when a capture starts.
    func requestAuthorizationIfNeeded() {
        guard available, !requested else { return }
        requested = true
        UNUserNotificationCenter.current().requestAuthorization(options: [.alert, .sound]) { _, _ in }
    }

    /// Posts only while the app is not the active application (otherwise the window shows it).
    func postIfInactive(title: String, body: String, savedFile: String) {
        guard available, !NSApp.isActive else { return }
        let content = UNMutableNotificationContent()
        content.title = title
        content.body = body
        content.sound = .default
        if !savedFile.isEmpty {
            content.categoryIdentifier = Self.savedCategory
            content.userInfo = [Self.fileKey: savedFile]
        }
        let request = UNNotificationRequest(identifier: UUID().uuidString, content: content, trigger: nil)
        UNUserNotificationCenter.current().add(request) { _ in }
    }

    /// The button's identifier and the file's key, for the delegate (which is not on the main actor).
    fileprivate nonisolated static func fileToShow(_ response: UNNotificationResponse) -> String? {
        guard response.actionIdentifier == "show-in-finder" else { return nil }
        return response.notification.request.content.userInfo["file"] as? String
    }
}

/// A click on "Show in Finder" (a click on the notification itself just activates the app).
private final class NotificationClicks: NSObject, UNUserNotificationCenterDelegate {
    func userNotificationCenter(_ center: UNUserNotificationCenter, didReceive response: UNNotificationResponse,
                                withCompletionHandler completionHandler: @escaping () -> Void) {
        if let file = Notifier.fileToShow(response) {
            DispatchQueue.main.async { MainActor.assumeIsolated { WindowModel.showInFinder(file) } }
        }
        completionHandler()
    }
}
