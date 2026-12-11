// mac-turbo-thermostat-menu: a menu bar icon that shows what the daemon is doing.
//
// Read-only and unprivileged. It reads the key=value status file the daemon
// rewrites every few seconds (/var/run/mac-turbo-thermostat.status) and never
// switches anything itself. If the file is missing, stale or its pid is gone,
// it reports the daemon as stopped and asks the daemon binary (--status) for
// the real Turbo state instead.
//
// Icon: bolt = Turbo ON, crossed-out bolt = Turbo OFF, leaf = mode lpm,
// warning triangle = daemon stopped, failing to switch, or config error.

import AppKit

/// --status-file PATH reads another file (for trying it out).
let statusPath: String = {
    let a = CommandLine.arguments
    if let i = a.firstIndex(of: "--status-file"), i + 1 < a.count { return a[i + 1] }
    return "/var/run/mac-turbo-thermostat.status"
}()
let daemonPath = "/usr/local/libexec/mac-turbo-thermostatd"
let logPath = "/var/log/mac-turbo-thermostat.log"
let appName = "Turbo Thermostat" // shown in the tooltip and to VoiceOver
let showTempKey = "ShowTemperature"

/// One reading of the status file.
struct DaemonState {
    let v: [String: String]

    func str(_ k: String) -> String? { v[k].flatMap { $0.isEmpty ? nil : $0 } }
    func num(_ k: String) -> Double? { v[k].flatMap(Double.init) }
    func date(_ k: String) -> Date? { num(k).flatMap { $0 > 0 ? Date(timeIntervalSince1970: $0) : nil } }

    static func read() -> DaemonState? {
        guard let data = FileManager.default.contents(atPath: statusPath),
              let text = String(data: data, encoding: .utf8) else { return nil }
        var v: [String: String] = [:]
        for line in text.split(separator: "\n") {
            guard let eq = line.firstIndex(of: "=") else { continue }
            v[String(line[..<eq])] = String(line[line.index(after: eq)...])
        }
        return v["version"] == nil ? nil : DaemonState(v: v)
    }

    /// The process that wrote the file still exists.
    var pidAlive: Bool {
        guard let pid = num("pid").map({ pid_t($0) }), pid > 0 else { return false }
        return kill(pid, 0) == 0 || errno == EPERM // root's process: EPERM still means it exists
    }

    /// Seconds since the daemon last wrote the file.
    var age: Double { abs(Date().timeIntervalSince1970 - (num("updated") ?? 0)) }

    /// Written recently: within 15 s, or 5 checks if the interval is longer.
    var isFresh: Bool { age <= max(15, 5 * (num("interval") ?? 2)) }

    /// Real Turbo state: CPUID if known, else what the daemon last commanded.
    var turboOn: Bool {
        if let hw = num("hw"), hw >= 0 { return hw == 1 }
        return str("turbo") == "on"
    }
}

/// Turbo state from `mac-turbo-thermostatd --status` (when the daemon is not running).
func turboFromBinary() -> Bool? {
    guard FileManager.default.isExecutableFile(atPath: daemonPath) else { return nil }
    let p = Process()
    p.executableURL = URL(fileURLWithPath: daemonPath)
    p.arguments = ["--status"]
    let out = Pipe()
    p.standardOutput = out
    p.standardError = FileHandle.nullDevice
    do { try p.run() } catch { return nil }
    let data = out.fileHandleForReading.readDataToEndOfFile()
    p.waitUntilExit()
    let first = String(data: data, encoding: .utf8)?.split(separator: "\n").first ?? ""
    if first.hasPrefix("Turbo Boost OFF") { return false }
    if first.hasPrefix("Turbo Boost ON") { return true }
    return nil
}

func clock(_ d: Date) -> String {
    let f = DateFormatter()
    f.dateStyle = Calendar.current.isDateInToday(d) ? .none : .short
    f.timeStyle = .short
    return f.string(from: d)
}

func ago(_ d: Date) -> String {
    let s = max(0, Int(Date().timeIntervalSince(d)))
    if s < 60 { return "just now" }
    if s < 3600 { return "\(s / 60) min ago" }
    if s < 86400 { return "\(s / 3600) h \(s % 3600 / 60) min ago" }
    return "since \(clock(d))"
}

final class Controller: NSObject, NSMenuDelegate {
    let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
    let menu = NSMenu()
    var timer: Timer?
    var lastSlowCheck = Date.distantPast
    var fallbackTurbo: Bool?
    var iconName = ""
    var lastButton = ""
    /// Right after wake the file is from before sleep until the daemon's next check.
    var wakeGraceUntil = Date.distantPast

    override init() {
        super.init()
        UserDefaults.standard.register(defaults: [showTempKey: false])
        menu.delegate = self
        menu.autoenablesItems = false
        item.menu = menu
        NSWorkspace.shared.notificationCenter.addObserver(
            self, selector: #selector(didWake), name: NSWorkspace.didWakeNotification, object: nil)
        refresh()
        schedule(interval: 2)
    }

    @objc func didWake() {
        wakeGraceUntil = Date().addingTimeInterval(60)
        refresh()
    }

    func schedule(interval: TimeInterval) {
        if let t = timer, abs(t.timeInterval - interval) < 0.01 { return }
        timer?.invalidate()
        let t = Timer(timeInterval: interval, target: self, selector: #selector(tick), userInfo: nil, repeats: true)
        t.tolerance = interval / 4
        RunLoop.main.add(t, forMode: .common) // keeps updating while the menu is open
        timer = t
    }

    @objc func tick() { refresh() }

    func menuNeedsUpdate(_ menu: NSMenu) { refresh(rebuild: true) }

    func symbol(_ name: String, _ label: String) -> NSImage? {
        let img = NSImage(systemSymbolName: name, accessibilityDescription: label)
        img?.isTemplate = true
        return img
    }

    /// Updates the icon. The menu is rebuilt only when it is about to open
    /// (rebuilding an open menu would reset its highlight).
    func refresh(rebuild: Bool = false) {
        let st = DaemonState.read()
        let alive = st?.pidAlive ?? false
        // A running daemon whose file is old is busy (e.g. retrying at boot) or just woke up.
        let live = alive && (st!.isFresh || Date() < wakeGraceUntil)
        let stuck = alive && !live
        if !live {
            // Asking the binary spawns a process: at most every 10 s.
            if Date().timeIntervalSince(lastSlowCheck) >= 10 {
                lastSlowCheck = Date()
                fallbackTurbo = turboFromBinary()
            }
        }
        if let s = st, live { schedule(interval: max(1, min(10, s.num("interval") ?? 2))) }
        else { schedule(interval: 5) }

        // Icon and optional temperature.
        let mode = live ? st?.str("mode") : nil
        let warn = !live || st?.str("retrying") == "1" || st?.str("config_error") == "1" || st?.str("lpm_error") == "1"
        let turboOn = live ? st!.turboOn : (fallbackTurbo ?? false)
        let turboText = live || fallbackTurbo != nil ? (turboOn ? "Turbo Boost ON" : "Turbo Boost OFF") : "Turbo Boost unknown"
        let (name, label): (String, String) =
            warn ? ("exclamationmark.triangle", "\(appName): needs attention")
            : mode == "lpm" && st?.str("lpm") == "1" ? ("leaf", "Low Power Mode")
            : turboOn ? ("bolt.fill", turboText) : ("bolt.slash", turboText)
        iconName = name
        let showTemp = UserDefaults.standard.bool(forKey: showTempKey) && live ? st?.num("temp_avg") : nil
        let key = "\(name)|\(label)|\(turboText)|\(warn)|\(showTemp.map { String(format: "%.0f", $0) } ?? "")"
        if key != lastButton, let btn = item.button {
            lastButton = key
            if let img = symbol(name, label) {
                btn.image = img
                btn.imagePosition = .imageLeading
            } else {
                btn.image = nil
            }
            var title = btn.image == nil ? (turboOn ? "T" : "t") : ""
            if let t = showTemp { title += String(format: " %.0f°", t) }
            btn.title = title
            btn.toolTip = "\(appName): " + (warn ? "\(turboText), needs attention" : label)
        }
        if rebuild { buildMenu(st: live ? st : nil, stuckFor: stuck ? st?.age : nil, turboText: turboText) }
    }

    func info(_ text: String, indent: Int = 0) {
        let mi = NSMenuItem(title: text, action: nil, keyEquivalent: "")
        mi.isEnabled = false
        mi.indentationLevel = indent
        menu.addItem(mi)
    }

    func buildMenu(st: DaemonState?, stuckFor: Double?, turboText: String) {
        menu.removeAllItems()
        let head = NSMenuItem(title: turboText, action: nil, keyEquivalent: "")
        head.isEnabled = false
        head.attributedTitle = NSAttributedString(string: turboText, attributes: [.font: NSFont.menuFont(ofSize: 0).bold])
        menu.addItem(head)

        if let s = st {
            let mode = s.str("mode") ?? "?"
            if let why = s.str("why") {
                let when = s.date("since").map { " · \(ago($0))" } ?? ""
                info("\(why)\(when)")
            }
            switch mode {
            case "auto": info("Mode: auto (by temperature, fans and power)")
            case "off": info("Mode: off (Turbo kept OFF)")
            case "lpm": info("Mode: lpm (Low Power Mode instead of the kext)")
            default: info("Mode: \(mode)")
            }
            if s.str("paused_until") == "-1" {
                info("Changed outside the daemon: left as it is until restart")
            } else if let until = s.date("paused_until") {
                info("Auto control paused until \(clock(until)) (changed outside the daemon)")
            }
            if let t = s.num("temp"), let a = s.num("temp_avg") {
                var parts = [String(format: "CPU %.0f°C (avg %.0f°C)", t, a)]
                if let f = s.num("fan_avg") { parts.append(String(format: "fan %.0f%%", f)) }
                if let w = s.num("power_avg") { parts.append(String(format: "%.0f W", w)) }
                info(parts.joined(separator: " · "))
            }
            if mode == "auto", let off = s.num("off_temp"), let on = s.num("on_temp") {
                info(String(format: "Turbo OFF at avg ≥ %.0f°C, back ON at ≤ %.0f°C", off, on))
            }
            if mode == "auto", !s.turboOn, s.str("paused_until") == "0", let nb = s.date("on_not_before") {
                info("Turbo stays OFF at least until \(clock(nb))")
            }
            if s.str("lpm") == "1" {
                let cap = s.num("lpm_cap_mhz").map { String(format: " (CPU capped at %.1f GHz)", $0 / 1000) } ?? ""
                info("Low Power Mode ON\(cap)")
            }
            if s.str("retrying") == "1" { info("⚠︎ Could not turn Turbo OFF yet; retrying") }
            if s.str("lpm_error") == "1" {
                info(s.str("lpm") == "0" ? "⚠︎ Low Power Mode could not be turned on (see the log)" : "⚠︎ Low Power Mode: see the log")
            }
            if mode == "lpm", s.str("lpm") == "0", s.str("lpm_error") != "1" {
                info("Low Power Mode is off (turned off by hand?): back on at the next daemon start")
            }
            if s.str("config_error") == "1" { info("⚠︎ Settings file invalid: running as mode off until fixed") }
        } else if let a = stuckFor {
            info(String(format: "⚠︎ The daemon is not responding (last update %.0f s ago)", a))
            info("Check: ./scripts/status.sh", indent: 1)
        } else {
            info("⚠︎ The daemon is not running")
            info("Check: ./scripts/status.sh", indent: 1)
        }

        menu.addItem(.separator())
        let temp = NSMenuItem(title: "Show Temperature in Menu Bar", action: #selector(toggleTemp), keyEquivalent: "")
        temp.target = self
        temp.state = UserDefaults.standard.bool(forKey: showTempKey) ? .on : .off
        menu.addItem(temp)
        let log = NSMenuItem(title: "Open Log", action: #selector(openLog), keyEquivalent: "")
        log.target = self
        log.isEnabled = FileManager.default.fileExists(atPath: logPath)
        menu.addItem(log)
        menu.addItem(.separator())
        let quit = NSMenuItem(title: "Quit Menu Bar Icon", action: #selector(quit), keyEquivalent: "q")
        quit.target = self
        menu.addItem(quit)
    }

    @objc func toggleTemp() {
        let d = UserDefaults.standard
        d.set(!d.bool(forKey: showTempKey), forKey: showTempKey)
        refresh()
    }

    @objc func openLog() {
        let p = Process()
        p.executableURL = URL(fileURLWithPath: "/usr/bin/open")
        p.arguments = ["-a", "Console", logPath]
        try? p.run()
    }

    @objc func quit() { NSApp.terminate(nil) } // exit 0: launchd leaves it stopped until next login
}

extension NSFont {
    var bold: NSFont { NSFontManager.shared.convert(self, toHaveTrait: .boldFontMask) }
}

let app = NSApplication.shared
app.setActivationPolicy(.accessory) // no Dock icon
let controller = Controller()
if CommandLine.arguments.contains("--dump") { // print the icon and menu once (for testing)
    controller.refresh(rebuild: true)
    let b = controller.item.button
    print("icon=\(controller.iconName) title=\(b?.title ?? "") tooltip=\(b?.toolTip ?? "")")
    for mi in controller.menu.items {
        print(mi.isSeparatorItem ? "---" : String(repeating: "  ", count: mi.indentationLevel) + mi.title + (mi.isEnabled ? "" : "  [info]"))
    }
    exit(0)
}
app.run()
