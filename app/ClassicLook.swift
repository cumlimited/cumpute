// SPDX-License-Identifier: GPL-3.0-only
import AppKit

/// The app as it looked when it was called Cumpute, for those who miss it: five quick clicks on the mark in the sidebar with
/// Option held go there and back. It is a program of its own beside this one (app/classic, with everything but the window shared), so the two
/// looks never mix. Machines are processes of their own and keep running through the change.
enum ClassicLook {
    static let key = "classicLook"
    static var on: Bool { program != nil && UserDefaults.standard.bool(forKey: key) }
    private static let program: String? = {
        guard let path = Bundle.main.executableURL?.deletingLastPathComponent().appendingPathComponent("EssplodeView").path else { return nil }
        return FileManager.default.isExecutableFile(atPath: path) ? path : nil
    }()
    /// The app quits only to come back in its other look: no machine is suspended for that.
    private(set) static var changing = false

    /// The first thing the app does: hand over to the other program when the earlier look is chosen.
    static func enter() {
        guard on, let program else { return }
        var arguments = ([program] + CommandLine.arguments.dropFirst()).map { strdup($0) } + [nil]
        execv(program, &arguments) // returns only when it fails, and then the app opens as usual
    }

    /// Not while the app itself has work in hand, such as the keys it presses for an installation: that would stop with it.
    static func change(busy: Bool) {
        guard !changing, program != nil else { return }
        if busy { NSSound.beep(); return }
        guard Reopen.afterQuitting(Bundle.main.bundlePath) else { return }
        UserDefaults.standard.set(!on, forKey: key)
        UserDefaults.standard.synchronize()
        changing = true
        NSApp.terminate(nil)
    }
}
