// SPDX-License-Identifier: GPL-2.0-or-later
import SwiftUI
import UIKit

/// "That game closed Husk": noticed at the next launch, explained, and easy to send on.
///
/// A game that crashes takes Husk with it -- it runs in Husk's own process -- so nothing can be shown at the moment it
/// happens. Instead, a note is written when a game starts and removed when it is closed the normal way. A note still there
/// at the next launch means the game did not get to close: Husk shows what it knows from the previous run's log (kept as
/// husk-prev.log) and offers the whole report to share.
@MainActor
final class CrashReport: ObservableObject {
    static let shared = CrashReport()

    struct Report: Identifiable {
        let id = UUID()
        let game: String
        let appID: String
        let cause: Cause
        let when: Date?
        /// The previous run's last lines, for the sheet.
        let excerpt: [String]
        let logOffset: UInt64
        let nativeOffset: UInt64
    }

    enum Cause {
        case signal(Int)        // a fatal signal the crash handler recorded
        case startFailed        // the runtime said the game could not be started, and Husk closed after that
        case unknown            // no record of why: memory (iOS ends the app without a word), or Husk swiped away
        case diagnosed(AppDiagnosis)    // the run's log says why (AppDiagnosis)

        var title: String {
            switch self {
            case .signal: return "The game crashed"
            case .startFailed: return "The game could not start"
            case .unknown: return "Husk closed while the game was running"
            case .diagnosed(let d): return d.title
            }
        }
        var detail: String {
            switch self {
            case .signal(let s):
                let name = [11: "SIGSEGV, a bad memory access", 6: "SIGABRT, the game or a library gave up",
                            4: "SIGILL, an instruction this device does not run", 8: "SIGFPE, an arithmetic error",
                            12: "SIGSYS, a system call iOS does not allow"][s] ?? "signal \(s)"
                return "It stopped with \(name). The report has the full log of that run."
            case .startFailed:
                return "The runtime could not start it. The report says which part was missing."
            case .unknown:
                return "Nothing was recorded, which usually means iOS ended Husk for using too much memory, or Husk was closed from the app switcher."
            case .diagnosed(let d):
                return d.detail
            }
        }
        var fileTag: String {
            switch self {
            case .signal(let s): return "crash-sig\(s)"
            case .startFailed: return "crash-startFailed"
            case .unknown: return "crash-unknown"
            case .diagnosed(let d): return "crash-\(d.kind.rawValue)"
            }
        }
    }

    @Published var pending: Report?

    private static var docs: URL { FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0] }
    private static var marker: URL { docs.appendingPathComponent("running-game.json") }
    static var previousLogURL: URL { docs.appendingPathComponent("husk-prev.log") }

    // MARK: the note

    private static var running: TLApp?
    private static var runStartTime: Date?
    private static var runLogOffset: UInt64 = 0
    private static var runNativeOffset: UInt64 = 0
    private static var observers: [NSObjectProtocol] = []

    /// A game is starting: if Husk ends before `gameEnded`, the next launch will say so.
    ///
    /// Not while Husk is in the background, though: iOS ends background apps when it wants the memory, without a word,
    /// and that is not the game's doing. Nor while it is only inactive: swiping it away from the app switcher ends it with
    /// no background notice at all (it is merely inactive while the switcher is up), which read as a crash every time
    /// (a Geometry Dash session closed that way). The note goes when Husk stops being active and comes back with it.
    static func gameStarted(_ app: TLApp) {
        if running != nil { gameEnded() }
        running = app
        runStartTime = Date()
        let offsets = HuskLog.currentFileOffsets()
        runLogOffset = offsets.log
        runNativeOffset = offsets.native
        writeMarker()
        if observers.isEmpty {
            let nc = NotificationCenter.default
            observers.append(nc.addObserver(forName: UIApplication.willResignActiveNotification, object: nil, queue: .main) { _ in
                try? FileManager.default.removeItem(at: marker)
            })
            observers.append(nc.addObserver(forName: UIApplication.didBecomeActiveNotification, object: nil, queue: .main) { _ in
                writeMarker()
            })
        }
    }

    private static func writeMarker() {
        guard let app = running else { return }
        let info: [String: Any] = [
            "id": app.id,
            "label": app.label,
            "time": (runStartTime ?? Date()).timeIntervalSince1970,
            "logOffset": runLogOffset,
            "nativeOffset": runNativeOffset,
        ]
        if let data = try? JSONSerialization.data(withJSONObject: info) { try? data.write(to: marker, options: .atomic) }
    }

    /// The game was closed the normal way; archive its run log for bulk inspection.
    static func gameEnded() {
        let app = running
        let started = runStartTime
        let logOffset = runLogOffset
        let nativeOffset = runNativeOffset
        running = nil
        runStartTime = nil
        runLogOffset = 0
        runNativeOffset = 0
        try? FileManager.default.removeItem(at: marker)

        guard let app else { return }
        let huskSlice = HuskLog.readSlice(of: HuskLog.logFileURL, from: logOffset) ?? ""
        let nativeSlice = HuskLog.readSlice(of: HuskLog.nativeLogURL, from: nativeOffset) ?? ""
        let what: String
        let statusTag: String
        if let d = AppDiagnosis.fromLog(huskSlice + "\n" + nativeSlice) {
            what = d.title
            statusTag = "failed-\(d.kind.rawValue)"
        } else if huskSlice.contains("the game could not be started") || huskSlice.contains("native: launch refused") {
            what = "The game could not start"
            statusTag = "failed"
        } else {
            what = "Ended"
            statusTag = "ended"
        }
        saveRunLog(
            game: app.label,
            appID: app.id,
            packageName: app.packageName,
            apks: app.apks,
            engine: app.report?.nativeEngine.map { "\($0)" },
            what: what,
            statusTag: statusTag,
            started: started,
            huskLog: huskSlice,
            nativeLog: nativeSlice
        )
    }

    /// At launch: was a game running when Husk last ended?
    func checkPreviousRun() {
        guard let data = try? Data(contentsOf: Self.marker),
              let info = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else { return }
        try? FileManager.default.removeItem(at: Self.marker)
        let logOffset = (info["logOffset"] as? NSNumber)?.uint64Value ?? 0
        let nativeOffset = (info["nativeOffset"] as? NSNumber)?.uint64Value ?? 0
        let huskText = HuskLog.readSlice(of: Self.previousLogURL, from: logOffset) ?? ""
        let lines = huskText.split(separator: "\n", omittingEmptySubsequences: true).map(String.init)
        var cause = Cause.unknown
        if let fatal = lines.last(where: { $0.contains("*** FATAL SIGNAL") }),
           let n = fatal.split(separator: " ").compactMap({ Int($0) }).first {
            cause = .signal(n)
        } else if lines.contains(where: { $0.contains("the game could not be started") || $0.contains("native: launch refused") }) {
            cause = .startFailed
        }
        // The native output too: what a game said as it died (an engine giving up) is there, and may not be in husk.log yet
        let native = HuskLog.readSlice(of: HuskLog.previousNativeLogURL, from: nativeOffset) ?? ""
        if let d = AppDiagnosis.fromLog(huskText + "\n" + native) { cause = .diagnosed(d) }
        let time = (info["time"] as? Double).map { Date(timeIntervalSince1970: $0) }
        let game = info["label"] as? String ?? "A game"
        let appID = info["id"] as? String ?? ""
        let report = Report(
            game: game, appID: appID, cause: cause, when: time,
            excerpt: Array(Self.interesting(lines).suffix(14)),
            logOffset: logOffset, nativeOffset: nativeOffset
        )
        pending = report
        HuskLog.log("crash", "\(report.game) did not close normally last run: \(cause.title)")
        let app = TranslationLayerStore.shared.apps.first(where: { $0.id == appID })
        Self.saveRunLog(
            game: game,
            appID: appID,
            packageName: app?.packageName,
            apks: app?.apks ?? [],
            engine: app?.report?.nativeEngine.map { "\($0)" },
            what: cause.title,
            statusTag: cause.fileTag,
            started: time,
            huskLog: huskText.isEmpty ? "(not kept)\n" : huskText,
            nativeLog: native.isEmpty ? "(none)\n" : native
        )
        switch cause {
        case .signal: GameStatusStore.shared.record(appID, .crashed)
        case .startFailed: GameStatusStore.shared.record(appID, .failed)
        case .unknown: break
        case .diagnosed(let d): GameStatusStore.shared.record(appID, .crashed, diagnosis: d)
        }
    }

    /// The lines of a log worth a glance: the runtime's and the crash handler's, not the JIT's housekeeping.
    private static func interesting(_ lines: [String]) -> [String] {
        lines.filter { l in
            !l.contains("csops status") && !l.contains("[husk-jit]") && !l.contains("[jit]") && !l.contains("[guest]")
                && !l.contains("[boot]") && !l.contains("[prev]")
        }
    }

    // MARK: the report

    /// Everything in one text file: what happened, this device, and both logs of the run that ended.
    static func writeReport(_ r: Report) -> URL? {
        let app = TranslationLayerStore.shared.apps.first(where: { $0.id == r.appID })
        let huskText = HuskLog.readSlice(of: previousLogURL, from: r.logOffset) ?? "(not kept)\n"
        let nativeText = HuskLog.readSlice(of: HuskLog.previousNativeLogURL, from: r.nativeOffset) ?? "(none)\n"
        let text = formatReportText(
            game: r.game,
            packageName: app?.packageName,
            apks: app?.apks ?? [],
            engine: app?.report?.nativeEngine.map { "\($0)" },
            what: r.cause.title,
            started: r.when,
            huskLog: huskText.isEmpty ? "(not kept)\n" : huskText,
            nativeLog: nativeText.isEmpty ? "(none)\n" : nativeText
        )
        let safe = sanitizeFilename(r.game)
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("Husk crash report - \(safe).txt")
        do { try text.write(to: url, atomically: true, encoding: .utf8) } catch { return nil }
        return url
    }

    private static func formatReportText(
        game: String,
        packageName: String?,
        apks: [String],
        engine: String?,
        what: String,
        started: Date?,
        huskLog: String,
        nativeLog: String
    ) -> String {
        let info = Bundle.main.infoDictionary ?? [:]
        var text = """
        Husk run report
        ===============
        Game     : \(game)
        What     : \(what)
        Started  : \(started.map { ISO8601DateFormatter().string(from: $0) } ?? "?")
        Husk     : \(info["CFBundleShortVersionString"] as? String ?? "?") (\(info["CFBundleVersion"] as? String ?? "?")) \(info["HuskBuildCommit"] as? String ?? "")
        Device   : \(HuskLog.deviceModel), \(UIDevice.current.systemName) \(UIDevice.current.systemVersion)

        """
        if let packageName { text += "Package  : \(packageName)\n" }
        if !apks.isEmpty { text += "APKs     : \(apks.map { ($0 as NSString).lastPathComponent }.joined(separator: ", "))\n" }
        if let engine { text += "Engine   : \(engine)\n" }
        text += "\n---- husk.log of that run ----\n"
        text += huskLog
        if !huskLog.hasSuffix("\n") { text += "\n" }
        text += "\n---- native output of that run ----\n"
        text += nativeLog
        if !nativeLog.hasSuffix("\n") { text += "\n" }
        return text
    }

    private static let runDateFormatter: DateFormatter = {
        let f = DateFormatter()
        f.locale = Locale(identifier: "en_US_POSIX")
        f.dateFormat = "yyyy-MM-dd_HH-mm-ss"
        return f
    }()

    private static func sanitizeFilename(_ name: String) -> String {
        let bad = CharacterSet(charactersIn: "/:\\?%*|\"<>")
        let cleaned = name.components(separatedBy: bad).joined(separator: "-")
            .trimmingCharacters(in: .whitespacesAndNewlines)
        return cleaned.isEmpty ? "Unknown" : String(cleaned.prefix(80))
    }

    /// Saves a self-contained log file for one app run under `Documents/Logs/<App>/`.
    private static func saveRunLog(
        game: String,
        appID: String,
        packageName: String?,
        apks: [String],
        engine: String?,
        what: String,
        statusTag: String,
        started: Date?,
        huskLog: String,
        nativeLog: String
    ) {
        let folderLabel = packageName.map { "\(game) (\($0))" } ?? (game.isEmpty ? appID : game)
        let dir = HuskLog.logsDirectoryURL.appendingPathComponent(sanitizeFilename(folderLabel), isDirectory: true)
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)

        let stamp = runDateFormatter.string(from: started ?? Date())
        let tag = sanitizeFilename(statusTag)
        var url = dir.appendingPathComponent("\(stamp)_\(tag).txt")
        var n = 2
        while FileManager.default.fileExists(atPath: url.path) {
            url = dir.appendingPathComponent("\(stamp)_\(tag)-\(n).txt")
            n += 1
        }

        let text = formatReportText(
            game: game,
            packageName: packageName,
            apks: apks,
            engine: engine,
            what: what,
            started: started,
            huskLog: huskLog.isEmpty ? "(empty)\n" : huskLog,
            nativeLog: nativeLog.isEmpty ? "(empty)\n" : nativeLog
        )
        do {
            try text.write(to: url, atomically: true, encoding: .utf8)
            HuskLog.log("log", "saved run log: Logs/\(dir.lastPathComponent)/\(url.lastPathComponent)")
        } catch {
            HuskLog.log("log", "failed to save run log: \(error.localizedDescription)")
        }
    }
}

/// The sheet shown at launch after a game ended Husk.
struct CrashReportSheet: View {
    let report: CrashReport.Report
    @Environment(\.dismiss) private var dismiss
    @State private var file: URL?
    @State private var reporting: CompatSubject?

    /// The game, for a report to the compatibility list.
    private var subject: CompatSubject? {
        guard let app = TranslationLayerStore.shared.apps.first(where: { $0.id == report.appID }), let pkg = app.packageName else { return nil }
        return CompatSubject(package: pkg, name: app.label, isGame: LibraryItem.game(app).isGame, iconPath: app.iconPath,
                             crash: "\(report.cause.title). \(report.cause.detail)")
    }

    var body: some View {
        NavigationStack {
            ScrollView {
                VStack(alignment: .leading, spacing: 18) {
                    HStack(spacing: 14) {
                        Image(systemName: "exclamationmark.triangle.fill")
                            .font(.system(size: 30)).foregroundStyle(.orange)
                        VStack(alignment: .leading, spacing: 3) {
                            Text(report.cause.title).font(.title3.weight(.semibold))
                            Text(report.game).foregroundStyle(.secondary)
                        }
                    }
                    Text(report.cause.detail).font(.callout)

                    if !report.excerpt.isEmpty {
                        VStack(alignment: .leading, spacing: 6) {
                            Text("Last lines").font(.footnote.weight(.semibold)).foregroundStyle(.secondary)
                            Text(report.excerpt.joined(separator: "\n"))
                                .font(.system(size: 10.5, design: .monospaced))
                                .textSelection(.enabled)
                                .frame(maxWidth: .infinity, alignment: .leading)
                                .padding(10)
                                .background(Color(.secondarySystemBackground), in: RoundedRectangle(cornerRadius: 10))
                        }
                    }

                    if let file {
                        HuskShareLink(item: file) {
                            Label("Share Report", systemImage: "square.and.arrow.up")
                                .frame(maxWidth: .infinity).padding(.vertical, 6)
                        }
                        .buttonStyle(.borderedProminent)
                    }
                    if let subject {
                        Button { reporting = subject } label: {
                            Label("Report to the Compatibility List", systemImage: "list.bullet.clipboard")
                                .frame(maxWidth: .infinity).padding(.vertical, 6)
                        }
                        .buttonStyle(.bordered)
                    }
                    Text("The report holds the full log of that run and which device and build it was on. Nothing is sent anywhere unless you share it.")
                        .font(.footnote).foregroundStyle(.secondary)
                }
                .padding(20)
            }
            .navigationTitle("Crash Report")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar { ToolbarItem(placement: .confirmationAction) { Button("Done") { dismiss() } } }
        }
        .task { file = CrashReport.writeReport(report) }
        .sheet(item: $reporting) { CompatReportSheet(subject: $0) }
    }
}
