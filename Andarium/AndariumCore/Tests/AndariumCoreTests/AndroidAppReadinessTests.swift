// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// A guest that answers the launch checks over the adb wire.
private final class AnswerShell {
    private struct Signer: AdbSigner {
        func sign(token: Data) throws -> Data { Data(count: 256) }
    }

    private var answers: [String: GuestShellOutput]
    private(set) var asked: [String] = []
    var disconnectAt: String?

    static let homeAnswer =
        "priority=0 preferredOrder=0 match=0x108000 specificIndex=-1 isDefault=true\ncom.android.launcher3/com.android.launcher3.uioverrides.QuickstepLauncher\n"
    static let launcherResumed = """
        ACTIVITY MANAGER ACTIVITIES (dumpsys activity activities)
          topResumedActivity=ActivityRecord{1a2b3c u0 com.android.launcher3/.uioverrides.QuickstepLauncher t5}
          ResumedActivity: ActivityRecord{1a2b3c u0 com.android.launcher3/.uioverrides.QuickstepLauncher t5}
        """

    init(home: String = homeAnswer, setup: String? = "1", resumed: String? = launcherResumed) {
        answers = [
            AndroidAppReadiness.homeCommand: GuestShellOutput(text: "boot\nstorage\n" + home, exitCode: 0)
        ]
        if let setup {
            answers[AndroidAppReadiness.setupCommand] = GuestShellOutput(text: setup + "\n", exitCode: 0)
            answers[AndroidAppReadiness.setupAndResumeCommand] = GuestShellOutput(
                text: setup + "\n" + (setup == "1" ? resumed ?? "" : ""), exitCode: 0)
        }
    }

    func set(_ command: String, _ output: GuestShellOutput?) { answers[command] = output }

    func check(homeReached: Bool = false, split: Bool = false) throws -> AndroidAppReadiness.State {
        let prefix = AdbConnection.shellService("")
        let answer: FakeAdbd.Service = { [answers, disconnectAt] stream in
            let command = String(stream.service.dropFirst(prefix.count))
            if command == disconnectAt { throw AdbError.guestGone }
            let output = answers[command] ?? GuestShellOutput(text: "", exitCode: 127)
            let data = Data(output.text.utf8)
            if split {
                for byte in data {
                    try stream.send(ShellPacket(id: ShellPacket.stdout, data: Data([byte])).encoded())
                }
            } else {
                try stream.send(ShellPacket(id: ShellPacket.stdout, data: data).encoded())
            }
            if let exit = output.exitCode {
                try stream.send(ShellPacket(id: ShellPacket.exit, data: Data([UInt8(exit)])).encoded())
            }
        }
        let adbd = FakeAdbd(auth: .on { _, _ in true }, services: [prefix + "*": answer])
        defer { adbd.shutdown() }
        let connector = ScriptedConnector { adbd.client }
        let session = AdbSession(connector: connector, signer: Signer(), clock: GuestRunClock())
        defer {
            asked = adbd.servicesOpened.map { String($0.dropFirst(prefix.count)) }
            #expect(connector.attemptCount == 1)
            #expect(adbd.tokensIssued == 1)
        }
        return try AndroidAppReadiness.check(session: session, homeReached: homeReached)
    }
}

struct AndroidAppReadinessTests {
    @Test func twoShellsPerAuthenticatedLook() throws {
        let shell = AnswerShell()
        #expect(try shell.check() == .ready)
        #expect(shell.asked == [AndroidAppReadiness.homeCommand, AndroidAppReadiness.setupAndResumeCommand])
        #expect(try shell.check(homeReached: true) == .ready)
        #expect(shell.asked == [AndroidAppReadiness.homeCommand, AndroidAppReadiness.setupCommand])
        #expect(try shell.check(split: true) == .ready)
    }

    @Test func onlyOrderedCompleteMarkersAdvanceEachDeadlineOnce() {
        var home = AndroidAppReadiness.Progress.home
        #expect(home.nextLimit(after: Data("boot".utf8)) == nil)
        #expect(home.nextLimit(after: Data("\nstor".utf8)) == .seconds(15))
        #expect(home.nextLimit(after: Data("age\npriority=0".utf8)) == .seconds(5))
        #expect(home.nextLimit(after: Data("boot\nstorage\n".utf8)) == nil)

        var together = AndroidAppReadiness.Progress.home
        #expect(together.nextLimit(after: Data("boot\nstorage\n".utf8)) == .seconds(5))
        var reversed = AndroidAppReadiness.Progress.home
        #expect(reversed.nextLimit(after: Data("storage\nboot\n".utf8)) == nil)

        var setup = AndroidAppReadiness.Progress.setupAndResume
        #expect(setup.nextLimit(after: Data("1".utf8)) == nil)
        #expect(setup.nextLimit(after: Data("\n".utf8)) == .seconds(10))
        #expect(setup.nextLimit(after: Data("1\n".utf8)) == nil)
    }

    @Test func aDisconnectEndsTheLookAndTheNextOneStartsOver() throws {
        let shell = AnswerShell()
        shell.disconnectAt = AndroidAppReadiness.setupAndResumeCommand
        #expect(throws: AdbError.guestGone) { try shell.check() }
        #expect(shell.asked == [AndroidAppReadiness.homeCommand, AndroidAppReadiness.setupAndResumeCommand])
        shell.disconnectAt = nil
        #expect(try shell.check() == .ready)
        #expect(shell.asked.first == AndroidAppReadiness.homeCommand)
    }

    @Test func aReadyAnswerWithoutAnExitStatusStopsTheLook() throws {
        for exit: Int? in [nil, 1] {
            let shell = AnswerShell()
            shell.set(
                AndroidAppReadiness.homeCommand,
                GuestShellOutput(text: "boot\nstorage\n" + AnswerShell.homeAnswer, exitCode: exit))
            #expect(try shell.check() == .notYet)
            #expect(shell.asked == [AndroidAppReadiness.homeCommand])
            let setup = AnswerShell()
            setup.set(
                AndroidAppReadiness.setupAndResumeCommand,
                GuestShellOutput(text: "1\n" + AnswerShell.launcherResumed, exitCode: exit))
            #expect(try setup.check() == .notYet)
        }
    }

    @Test func anAppInFrontIsReadyOnceHomeWasSeenInTheRun() throws {
        let settings = """
            topResumedActivity=ActivityRecord{7f u0 com.android.settings/.Settings t9}
            ResumedActivity: ActivityRecord{7f u0 com.android.settings/.Settings t9}
            """
        // Before the run saw Home, an app in front does not say the start is over.
        let before = AnswerShell(resumed: settings)
        #expect(try before.check(homeReached: false) == .notYet)
        // After it, it is the normal state of a running Android, and Home's resume is not asked again.
        let after = AnswerShell(resumed: settings)
        #expect(try after.check(homeReached: true) == .ready)
        #expect(!after.asked.contains(AndroidAppReadiness.setupAndResumeCommand))
        // Every other question is still asked and still answered.
        let noHome = AnswerShell(home: "", resumed: settings)
        #expect(try noHome.check(homeReached: true) == .notYet)
        let unfinished = AnswerShell(setup: "0", resumed: settings)
        #expect(try unfinished.check(homeReached: true) == .setupUnfinished)
        let unknown = AnswerShell(setup: nil, resumed: settings)
        unknown.set(AndroidAppReadiness.setupCommand, GuestShellOutput(text: "null\n", exitCode: 0))
        #expect(try unknown.check(homeReached: true) == .notYet)
    }

    @Test func theSetupIsAskedForTheUserInTheForeground() {
        #expect(AndroidAppReadiness.setupCommand == "settings --user current get secure user_setup_complete")
    }

    @Test func onlyAnAffirmativeSetupAnswerIsReady() throws {
        // A query that fails, says nothing, says null, or says anything but 1 or 0 is not "ready".
        for answer in [("", 255), ("", 0), ("null\n", 0), ("2\n", 0), ("Error: no such user\n", 1), ("1\n", 1)] {
            let shell = AnswerShell(setup: nil)
            shell.set(AndroidAppReadiness.setupCommand, GuestShellOutput(text: answer.0, exitCode: answer.1))
            #expect(try shell.check(homeReached: true) == .notYet, "\(answer)")
            shell.set(
                AndroidAppReadiness.setupAndResumeCommand,
                GuestShellOutput(text: answer.0 + AnswerShell.launcherResumed, exitCode: answer.1))
            #expect(try shell.check() == .notYet, "\(answer)")
        }
        let unanswered = AnswerShell(setup: nil)
        #expect(try unanswered.check() == .notYet)
    }

    @Test func anUnfinishedSetupIsSaid() throws {
        let shell = AnswerShell(setup: "0")
        #expect(try shell.check() == .setupUnfinished)
    }

    @Test func eachMissingPieceIsNotYet() throws {
        for prefix in ["", "boot\n", "storage\n", "storage\nboot\n", "boot\nstarting\n"] {
            let shell = AnswerShell()
            shell.set(
                AndroidAppReadiness.homeCommand, GuestShellOutput(text: prefix + AnswerShell.homeAnswer, exitCode: 0))
            #expect(try shell.check() == .notYet)
            #expect(try shell.check(homeReached: true) == .notYet)
        }
    }

    @Test func theHomeScreenMustHaveResumedAndItsResumeIsObserved() throws {
        // Another app, or nothing, resumed: not yet. The home activity resumed: ready.
        let other = "topResumedActivity=ActivityRecord{1 u0 com.android.settings/.Settings t9}"
        #expect(try AnswerShell(resumed: other).check() == .notYet)
        #expect(try AnswerShell(resumed: nil).check() == .notYet)
        // A package that only starts like the home's is not the home.
        let lookalike = "ResumedActivity: ActivityRecord{1 u0 com.android.launcher3x/.Main t9}"
        #expect(try AnswerShell(resumed: lookalike).check() == .notYet)
        // A line that is not about the resumed activity does not count: a stopped launcher is not resumed.
        let stopped = "  * ActivityRecord{1 u0 com.android.launcher3/.Main t5} state=STOPPED"
        #expect(try AnswerShell(resumed: stopped).check() == .notYet)
        // Also in the older form of the line.
        let old = "  mResumedActivity: ActivityRecord{1 u0 com.android.launcher3/.Main t5}"
        #expect(try AnswerShell(resumed: old).check() == .ready)
    }

    @Test func theHomePackageIsTheLastLineOfTheResolveAnswer() {
        #expect(AndroidAppReadiness.homePackage(in: AnswerShell.homeAnswer) == "com.android.launcher3")
        #expect(AndroidAppReadiness.homePackage(in: "No activity found") == nil)
        #expect(AndroidAppReadiness.homePackage(in: "") == nil)
        #expect(AndroidAppReadiness.homePackage(in: "x; id/y") == nil)
    }

    @Test func theSetupIsOnlyAskedOnceTheRestHolds() throws {
        let shell = AnswerShell(home: "No activity found", setup: "0")
        _ = try shell.check()
        #expect(shell.asked == [AndroidAppReadiness.homeCommand])
    }

    #if os(macOS)
    /// Run the two guest commands against stubs. A failed tool can still print
    /// the expected answer. The status must prevent it from passing the check.
    private func run(_ command: String, overriding stub: String = "") throws -> GuestShellOutput {
        let script = """
            getprop() { [ "$*" = sys.boot_completed ] && echo 1; }
            storage() { echo ready; }
            cmd() {
                [ "$*" = 'package resolve-activity --brief -a android.intent.action.MAIN -c android.intent.category.HOME' ] || return 1
                echo 'com.example.home/.Home'
            }
            settings() { [ "$*" = '--user current get secure user_setup_complete' ] && echo 1; }
            dumpsys() { [ "$*" = 'activity activities' ] && echo 'ResumedActivity: com.example.home/.Home'; }
            \(stub)
            \(command.replacingOccurrences(of: InternalStorage.command, with: "storage"))
            """
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/bin/sh")
        process.arguments = ["-c", script]
        let output = Pipe()
        process.standardInput = FileHandle.nullDevice
        process.standardOutput = output
        process.standardError = FileHandle.nullDevice
        let exited = DispatchSemaphore(value: 0)
        process.terminationHandler = { _ in exited.signal() }
        try process.run()
        guard exited.wait(timeout: .now() + 10) == .success else {
            process.terminate()
            throw AdbError.timedOut
        }
        let bytes = try output.fileHandleForReading.readToEnd() ?? Data()
        return GuestShellOutput(text: String(decoding: bytes, as: UTF8.self), exitCode: Int(process.terminationStatus))
    }

    @Test func homeProbeStopsOnTheFirstMissingOrFailedCheck() throws {
        let command = AndroidAppReadiness.homeCommand
        let ready = "boot\nstorage\ncom.example.home/.Home\n"
        #expect(try run(command) == GuestShellOutput(text: ready, exitCode: 0))
        for stub in ["getprop() { echo 0; }", "getprop() { :; }", "getprop() { echo 1; return 1; }"] {
            #expect(try run(command, overriding: stub) == GuestShellOutput(text: "", exitCode: 1))
        }
        for stub in ["storage() { echo starting; }", "storage() { :; }", "storage() { echo ready; return 1; }"] {
            #expect(try run(command, overriding: stub) == GuestShellOutput(text: "boot\n", exitCode: 1))
        }
        #expect(
            try run(command, overriding: "cmd() { echo com.example.home/.Home; return 2; }")
                == GuestShellOutput(text: ready, exitCode: 2))
    }

    @Test func onlyCompletedSetupQueriesTheResumedActivity() throws {
        let command = AndroidAppReadiness.setupAndResumeCommand
        let ready = "1\nResumedActivity: com.example.home/.Home\n"
        #expect(try run(command) == GuestShellOutput(text: ready, exitCode: 0))
        #expect(try run(command, overriding: "settings() { echo 0; }") == GuestShellOutput(text: "0\n", exitCode: 0))
        for stub in [
            "settings() { echo null; }", "settings() { echo 0; return 1; }", "settings() { echo 1; return 1; }",
        ] {
            #expect(try run(command, overriding: stub) == GuestShellOutput(text: "", exitCode: 1))
        }
        #expect(
            try run(command, overriding: "dumpsys() { echo 'ResumedActivity: com.example.home/.Home'; return 2; }")
                == GuestShellOutput(text: ready, exitCode: 2))
    }
    #endif
}

/// A scripted sequence of looks at Android, and a clock that only the waits
/// between them advance.
private final class Script: @unchecked Sendable {
    private let lock = NSLock()
    private var states: [AndroidAppReadiness.State]
    private var clock = Duration.zero
    private var sleeps: [Duration] = []

    init(_ states: [AndroidAppReadiness.State]) { self.states = states }

    var slept: [Duration] { lock.withLock { sleeps } }
    func next() -> AndroidAppReadiness.State { lock.withLock { states.isEmpty ? .notYet : states.removeFirst() } }
    func now() -> Duration { lock.withLock { clock } }
    func sleep(_ interval: Duration) {
        lock.withLock {
            clock += interval; sleeps.append(interval)
        }
    }
}

struct AndroidAppReadinessWaitTests {
    private func run(_ states: [AndroidAppReadiness.State], limit: Duration = .seconds(30)) async -> (
        AndroidAppReadiness.Outcome, [Duration]
    ) {
        let script = Script(states)
        let outcome = await AndroidAppReadiness.wait(
            check: { script.next() }, now: { script.now() }, sleep: { script.sleep($0) }, limit: limit)
        return (outcome, script.slept)
    }

    @Test func readyEndsTheWaitAtOnceNothingIsSleptForAfterIt() async {
        let (outcome, slept) = await run([.notYet, .notYet, .ready])
        #expect(outcome == .ready)
        #expect(slept == [AndroidAppReadiness.pollInterval, AndroidAppReadiness.pollInterval])
    }

    @Test func anUnfinishedSetupEndsTheWaitAtOnce() async {
        let (outcome, slept) = await run([.notYet, .setupUnfinished])
        #expect(outcome == .setupUnfinished)
        #expect(slept == [AndroidAppReadiness.pollInterval])
    }

    @Test func theWaitEndsWhenTheGuestsRunningTimeIsUp() async {
        let (outcome, slept) = await run([], limit: .seconds(2))
        #expect(outcome == .timedOut)
        // Five looks, 400 ms apart, bring the clock to the limit.
        #expect(slept.count == 5)
        let (late, _) = await run([.notYet, .notYet, .notYet, .notYet, .ready], limit: .seconds(30))
        #expect(late == .ready)
    }

    @Test func aCancelledWaitIsTimedOut() async {
        let task = Task {
            await AndroidAppReadiness.wait(
                check: { .notYet }, now: { .zero }, sleep: { _ in try? await Task.sleep(for: .milliseconds(5)) },
                limit: .seconds(10_000))
        }
        task.cancel()
        #expect(await task.value == .timedOut)
    }
}

struct AndroidAppSearchPreferenceTests {
    private func defaults() -> UserDefaults {
        let name = "andarium-search-pref-\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: name)!
        defaults.removePersistentDomain(forName: name)
        return defaults
    }

    @Test func searchIsOnUntilTurnedOff() {
        let defaults = defaults()
        let preference = AndroidAppSearchPreference(defaults: defaults)
        #expect(preference.isOn)
        preference.keep(false)
        #expect(!AndroidAppSearchPreference(defaults: defaults).isOn)
        preference.keep(true)
        #expect(AndroidAppSearchPreference(defaults: defaults).isOn)
    }

    @Test func whatTheIndexWasLastMadeToHoldIsKept() {
        let defaults = defaults()
        let preference = AndroidAppSearchPreference(defaults: defaults)
        #expect(preference.indexed == nil)
        preference.keepIndexed("on:abc")
        #expect(AndroidAppSearchPreference(defaults: defaults).indexed == "on:abc")
        preference.keepIndexed(nil)
        #expect(AndroidAppSearchPreference(defaults: defaults).indexed == nil)
    }
}
