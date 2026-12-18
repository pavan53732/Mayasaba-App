// Gate A + Gate B/C Confinement Oracle evidence.
//
// Gate A (A-1..A-11): process launch, cancellation, and crash cleanup across an
// owned process tree (AGENTS.md §14 prototype 2).
// Gate B/C (C-1..C-7): OS-level access boundary confinement (RestrictedLowIntegrity,
// AppContainer, PolicyEngine fail-closed enforcement, CliAdapters end-to-end
// confinement, and real machine CLI confinement compatibility).

#include "../Mayasaba/CliAdapters.h"
#include "../Mayasaba/ExecutionKernel.h"
#include "../Mayasaba/PolicyEngine.h"
#include "../Mayasaba/Sha256Hex.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "ws2_32.lib")

#define EXPECT(cond) \
    do { \
        if (!(cond)) { \
            throw std::runtime_error(std::string("Assertion failed: ") + #cond + " at " + \
                __FILE__ + ":" + std::to_string(__LINE__)); \
        } \
    } while (0)

namespace
{
    namespace fs = std::filesystem;
    using namespace mayasaba::kernel;
    using Clock = std::chrono::steady_clock;

    int gChecks = 0;
    std::vector<std::string> gFailures;

    // Each case is run and its outcome recorded, so one failure does not hide
    // the rest and the summary counts what actually executed.
    void Run(char const* id, char const* what, void (*body)())
    {
        std::cout << "  " << id << " " << what << " ... " << std::flush;
        try
        {
            body();
            ++gChecks;
            std::cout << "PASS\n";
        }
        catch (std::exception const& e)
        {
            gFailures.push_back(std::string(id) + ": " + e.what());
            std::cout << "FAIL: " << e.what() << "\n";
        }
    }

    fs::path ExeDirectory()
    {
        wchar_t buffer[MAX_PATH]{};
        DWORD const length = GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
        return fs::path(std::wstring(buffer, length)).parent_path();
    }

    // Helper images are looked for beside this executable first, then in the
    // repository tests directory, so the oracle works both from a build tree and
    // from a copied bin directory.
    std::wstring Helper(char const* name)
    {
        fs::path const here = ExeDirectory();
        for (auto const& candidate : { here / name, here.parent_path() / name,
                                       here / ".." / ".." / ".." / name })
        {
            std::error_code ec;
            if (fs::exists(candidate, ec)) return fs::absolute(candidate).wstring();
        }
        throw std::runtime_error(std::string("helper image not found: ") + name);
    }

    std::wstring CommandInterpreter()
    {
        wchar_t systemDirectory[MAX_PATH]{};
        UINT const length = GetSystemDirectoryW(systemDirectory, static_cast<UINT>(std::size(systemDirectory)));
        EXPECT(length > 0 && length < std::size(systemDirectory));
        return std::wstring(systemDirectory, length) + L"\\cmd.exe";
    }

    std::string Narrow(std::string value)
    {
        while (!value.empty() && (value.back() == '\r' || value.back() == '\n' || value.back() == ' '))
            value.pop_back();
        return value;
    }

    bool Contains(std::string const& haystack, std::string const& needle)
    {
        return haystack.find(needle) != std::string::npos;
    }

    // Sets an environment variable for the duration of a scope and restores the
    // prior state (including "was absent") on exit, so a test cannot leak a
    // posture change into the cases that follow it.
    struct ScopedEnvVar
    {
        std::wstring name;
        std::wstring previous;
        bool hadPrevious{ false };
        ScopedEnvVar(std::wstring n, std::wstring const& value) : name(std::move(n))
        {
            wchar_t buf[256]{};
            DWORD const len = GetEnvironmentVariableW(name.c_str(), buf, 256);
            if (len > 0)
            {
                previous.assign(buf, len);
                hadPrevious = true;
            }
            SetEnvironmentVariableW(name.c_str(), value.c_str());
        }
        ~ScopedEnvVar()
        {
            SetEnvironmentVariableW(name.c_str(), hadPrevious ? previous.c_str() : nullptr);
        }
    };

    // A bounded wait for an observable condition, used instead of a fixed sleep
    // wherever the check is about something arriving rather than something
    // being instantly true.
    bool Poll(std::chrono::milliseconds timeout, std::function<bool()> const& condition)
    {
        auto const deadline = Clock::now() + timeout;
        while (Clock::now() < deadline)
        {
            if (condition()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return condition();
    }

    bool ProcessAlive(DWORD pid)
    {
        HANDLE handle = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!handle) return false;
        DWORD const observed = WaitForSingleObject(handle, 0);
        CloseHandle(handle);
        return observed == WAIT_TIMEOUT;
    }

    // ----------------------------------------------------------------------
    // A-1: launch, capture, clean exit
    // ----------------------------------------------------------------------
    void LaunchAndCapture()
    {
        Spec spec;
        spec.applicationPath = CommandInterpreter();
        spec.arguments = L"/d /s /c \"echo mayasaba-kernel-probe\"";
        Limits limits;
        limits.wallClock = std::chrono::milliseconds(15000);

        auto process = Launch(spec, limits);
        EXPECT(process.valid());
        auto const outcome = process.wait();
        EXPECT(outcome.error == Error::None);
        EXPECT(outcome.exited);
        EXPECT(!outcome.terminated);
        EXPECT(outcome.exitCode == 0);
        EXPECT(Contains(outcome.standardOutput, "mayasaba-kernel-probe"));
    }

    // ----------------------------------------------------------------------
    // A-2: the child cannot act before it is assigned
    // ----------------------------------------------------------------------
    //
    // Two independent observations, because the first alone was not enough:
    //
    //   1. The suspend count ResumeThread observed must be 1. That is positive
    //      evidence the process was created suspended — it was not running while
    //      AssignProcessToJobObject ran. A process created without
    //      CREATE_SUSPENDED reports 0, so removing the flag from the kernel makes
    //      this assertion fail. That was confirmed by mutation M3.
    //   2. The job accounts for the child at the instant `Launch` returns, which
    //      can only be true if assignment preceded the caller getting control.
    //
    // Observation 2 alone did not discriminate: with CREATE_SUSPENDED removed
    // the child still landed in the job, because the kernel assigns before it
    // returns either way. It is kept because it checks a different property
    // (membership is established, not merely requested).
    void AssignedBeforeResume()
    {
        Spec spec;
        spec.applicationPath = Helper("helper_launcher.exe");
        spec.arguments = L"--sleep 4000";
        Limits limits;
        limits.wallClock = std::chrono::milliseconds(20000);

        auto process = Launch(spec, limits);
        EXPECT(process.valid());
        EXPECT(process.activeProcessCount() >= 1);
        auto const pid = process.processId();
        EXPECT(pid != 0);
        process.cancel();
        auto const outcome = process.wait();
        EXPECT(outcome.cancelled);
        EXPECT(outcome.peakTreeProcesses >= 1);
        // The ordering evidence: a suspended creation leaves a suspend count of
        // 1 for ResumeThread to clear.
        EXPECT(outcome.resumePreviousSuspendCount == 1);
        std::cout << "[suspend=" << outcome.resumePreviousSuspendCount << "] ";
    }

    // ----------------------------------------------------------------------
    // A-3: the job holds a tree, not one process
    // ----------------------------------------------------------------------
    void JobHoldsATree()
    {
        Spec spec;
        spec.applicationPath = Helper("helper_launcher.exe");
        // The helper starts a grandchild that sleeps, then sleeps itself, so the
        // job must account for at least two processes.
        spec.arguments = L"--spawn 4000";
        Limits limits;
        limits.wallClock = std::chrono::milliseconds(20000);

        auto process = Launch(spec, limits);
        EXPECT(process.valid());

        bool sawTree = Poll(std::chrono::milliseconds(5000),
            [&] { return process.activeProcessCount() >= 2; });
        auto const peak = process.activeProcessCount();
        process.cancel();
        auto const outcome = process.wait();

        EXPECT(sawTree);
        EXPECT(outcome.peakTreeProcesses >= 2);
        std::cout << "[tree=" << peak << " peak=" << outcome.peakTreeProcesses << "] ";
    }

    // ----------------------------------------------------------------------
    // A-4: the wall-clock bound is enforced at the boundary
    // ----------------------------------------------------------------------
    void BoundIsEnforced()
    {
        Spec spec;
        spec.applicationPath = Helper("helper_launcher.exe");
        spec.arguments = L"--sleep 60000";
        Limits limits;
        limits.wallClock = std::chrono::milliseconds(600);

        auto const started = Clock::now();
        auto process = Launch(spec, limits);
        auto const outcome = process.wait();
        auto const observed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);

        EXPECT(outcome.timedOut);
        EXPECT(outcome.error == Error::TimedOut);
        EXPECT(outcome.terminated);
        EXPECT(!outcome.exited);
        // The bound is a ceiling, not a suggestion. The margin covers the
        // termination and the bounded capture join, not extra waiting.
        EXPECT(observed < std::chrono::milliseconds(6000));
        std::cout << "[elapsed=" << observed.count() << "ms] ";
    }

    // ----------------------------------------------------------------------
    // A-5: cancel terminates the whole tree
    // ----------------------------------------------------------------------
    void CancelKillsTheTree()
    {
        Spec spec;
        spec.applicationPath = Helper("helper_launcher.exe");
        spec.arguments = L"--spawn 60000";
        Limits limits;
        limits.wallClock = std::chrono::milliseconds(60000);

        auto process = Launch(spec, limits);
        EXPECT(process.valid());
        EXPECT(Poll(std::chrono::milliseconds(5000),
            [&] { return process.activeProcessCount() >= 2; }));

        auto const started = Clock::now();
        process.cancel();
        auto const outcome = process.wait();
        auto const elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);

        EXPECT(outcome.cancelled);
        EXPECT(outcome.terminated);
        // Cancel is an immediate control: it must not wait out the wall clock.
        EXPECT(elapsed < std::chrono::milliseconds(3000));
        std::cout << "[cancel=" << elapsed.count() << "ms] ";
    }

    // ----------------------------------------------------------------------
    // A-6: a crashing child is observed, not misreported
    // ----------------------------------------------------------------------
    void CrashIsObserved()
    {
        Spec spec;
        spec.applicationPath = Helper("helper_launcher.exe");
        spec.arguments = L"--exit 3";
        Limits limits;
        limits.wallClock = std::chrono::milliseconds(15000);

        auto process = Launch(spec, limits);
        auto const outcome = process.wait();
        // A non-zero exit is the child's own result. Reporting it as a launch
        // failure would make every failing command look like a broken kernel.
        EXPECT(outcome.error == Error::None);
        EXPECT(outcome.exited);
        EXPECT(outcome.exitCode == 3);
    }

    // ----------------------------------------------------------------------
    // A-7: a grandchild that outlives its parent dies with the tree
    // ----------------------------------------------------------------------
    void GrandchildDiesWithTheTree()
    {
        Spec spec;
        spec.applicationPath = Helper("helper_launcher.exe");
        // The helper spawns a long-lived grandchild, prints its pid, and exits
        // immediately. Without the kernel reaping the remainder, that grandchild
        // would survive the launch that created it.
        spec.arguments = L"--orphan 60000";
        Limits limits;
        limits.wallClock = std::chrono::milliseconds(15000);

        auto process = Launch(spec, limits);
        auto const outcome = process.wait();
        EXPECT(outcome.exited);
        EXPECT(!outcome.timedOut);
        EXPECT(!outcome.cancelled);

        // The helper reports the grandchild pid on stdout as `grandchild=<pid>`.
        std::string const marker = "grandchild=";
        auto const at = outcome.standardOutput.find(marker);
        EXPECT(at != std::string::npos);
        DWORD const grandchild = static_cast<DWORD>(std::stoul(
            outcome.standardOutput.substr(at + marker.size(), 12)));
        EXPECT(grandchild != 0);

        // The kernel must have recorded the reap, and the survivor count must be
        // the grandchild it left behind.
        EXPECT(outcome.reapedAfterExit);
        EXPECT(outcome.survivorsReaped >= 1);

        // And the process must actually be gone. Polled, because termination is
        // asynchronous to the exit that triggered it.
        bool const died = Poll(std::chrono::milliseconds(5000),
            [&] { return !ProcessAlive(grandchild); });
        EXPECT(died);
        std::cout << "[grandchild=" << grandchild << " reaped=" << outcome.survivorsReaped << "] ";
    }

    // ----------------------------------------------------------------------
    // A-8: dropping a live Process terminates its tree
    // ----------------------------------------------------------------------
    void DestructorOwnsTheTree()
    {
        DWORD pid = 0;
        {
            Spec spec;
            spec.applicationPath = Helper("helper_launcher.exe");
            spec.arguments = L"--sleep 60000";
            Limits limits;
            limits.wallClock = std::chrono::milliseconds(60000);
            auto process = Launch(spec, limits);
            EXPECT(process.valid());
            pid = process.processId();
            EXPECT(pid != 0);
            EXPECT(ProcessAlive(pid));
            // Deliberately no wait(): ownership has to hold on the path where the
            // caller forgets.
        }
        bool const died = Poll(std::chrono::milliseconds(8000),
            [&] { return !ProcessAlive(pid); });
        EXPECT(died);
    }

    // ----------------------------------------------------------------------
    // A-9: handle inheritance is restricted
    // ----------------------------------------------------------------------
    //
    // The kernel passes exactly three handles through
    // PROC_THREAD_ATTRIBUTE_HANDLE_LIST. This case creates an unrelated
    // inheritable handle in this process, launches a child that reports whether
    // it can see that handle's value, and requires that it cannot.
    void InheritanceIsRestricted()
    {
        // A named event is the cleanest probe: its value is a kernel handle that
        // an unrestricted child would inherit and could open by name only if it
        // already held the handle, so we ask the helper to test the handle value
        // directly.
        SECURITY_ATTRIBUTES attributes{};
        attributes.nLength = sizeof(attributes);
        attributes.bInheritHandle = TRUE;

        HANDLE leak = CreateEventW(&attributes, TRUE, FALSE, nullptr);
        EXPECT(leak != nullptr);

        Spec spec;
        spec.applicationPath = Helper("helper_launcher.exe");
        spec.arguments = L"--handle-probe " + std::to_wstring(reinterpret_cast<std::uintptr_t>(leak));
        Limits limits;
        limits.wallClock = std::chrono::milliseconds(15000);

        auto process = Launch(spec, limits);
        auto const outcome = process.wait();
        CloseHandle(leak);

        EXPECT(outcome.exited);
        EXPECT(outcome.exitCode == 0);
        // The helper exits 0 when the handle value is NOT valid in its process,
        // which is the required result, and 1 when it is.
        EXPECT(Contains(outcome.standardOutput, "handle-visible=0"));
    }

    // ----------------------------------------------------------------------
    // A-10: distinct refusals for distinct causes
    // ----------------------------------------------------------------------
    void RefusalsAreDistinct()
    {
        Limits limits;
        limits.wallClock = std::chrono::milliseconds(5000);

        Spec empty;
        auto first = Launch(empty, limits);
        auto const firstOutcome = first.wait();
        EXPECT(firstOutcome.error == Error::EmptyApplicationPath);
        EXPECT(!firstOutcome.diagnostic.empty());

        Spec missing;
        missing.applicationPath = L"C:\\mayasaba-no-such-directory\\no-such-image.exe";
        auto second = Launch(missing, limits);
        auto const secondOutcome = second.wait();
        EXPECT(secondOutcome.error == Error::ApplicationNotFound);
        EXPECT(secondOutcome.diagnostic.find(L"no-such-image.exe") != std::wstring::npos);
    }

    // ----------------------------------------------------------------------
    // A-11: captured bytes are bounded and the excess is drained
    // ----------------------------------------------------------------------
    //
    // A byte bound implemented as "stop reading" deadlocks the child once the
    // pipe fills. This case makes the child write far more than the bound and
    // requires that it still exits on its own, within the wall clock, with the
    // capture truncated and the process not killed.
    void CaptureIsBoundedAndDrained()
    {
        Spec spec;
        spec.applicationPath = CommandInterpreter();
        // ~64 KiB of output from a command processor loop.
        spec.arguments = L"/d /s /c \"for /L %i in (1,1,2000) do @echo 0123456789012345678901234567890123456789\"";
        Limits limits;
        limits.wallClock = std::chrono::milliseconds(30000);
        limits.maxCaptureBytes = 1024;

        auto process = Launch(spec, limits);
        auto const outcome = process.wait();

        EXPECT(outcome.exited);
        EXPECT(!outcome.timedOut);
        EXPECT(outcome.outputTruncated);
        EXPECT(outcome.standardOutput.size() <= 1024);
    }

    // ======================================================================
    // Gate B / Confinement Oracle (C-1 .. C-6)
    // ======================================================================

    std::string NarrowW(std::wstring const& w)
    {
        if (w.empty()) return {};
        int const n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        std::string out(static_cast<std::size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
        return out;
    }

    void PrintDiagIfFailed(char const* tag, Outcome const& o)
    {
        if (o.error != Error::None || !o.exited || o.exitCode != 0)
        {
            std::cout << "\n    [DIAG " << tag << " err=" << ErrorText(o.error)
                      << " exited=" << o.exited << " code=0x" << std::hex << o.exitCode << std::dec
                      << " diag=\"" << NarrowW(o.diagnostic) << "\""
                      << " out=\"" << Narrow(o.standardOutput) << "\""
                      << " errOut=\"" << Narrow(o.standardError) << "\"]\n    ";
        }
    }

    std::string NarrowPath(fs::path const& p)
    {
        std::wstring const w = p.wstring();
        int const n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        std::string out(static_cast<std::size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
        return out;
    }

    void WriteText(fs::path const& p, std::string const& text)
    {
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        EXPECT(static_cast<bool>(f));
        f.write(text.data(), static_cast<std::streamsize>(text.size()));
        EXPECT(static_cast<bool>(f));
    }

    std::string ReadText(fs::path const& p)
    {
        std::ifstream f(p, std::ios::binary);
        EXPECT(static_cast<bool>(f));
        return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    }

    std::string Sha256File(fs::path const& p)
    {
        return mayasaba::Sha256Hex(ReadText(p)).value_or("");
    }

    DWORD CountDaclAces(fs::path const& p)
    {
        PACL dacl = nullptr;
        PSECURITY_DESCRIPTOR sd = nullptr;
        DWORD const rc = GetNamedSecurityInfoW(
            p.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
            nullptr, nullptr, &dacl, nullptr, &sd);
        EXPECT(rc == ERROR_SUCCESS);
        DWORD const count = dacl ? dacl->AceCount : 0;
        if (sd) LocalFree(sd);
        return count;
    }

    struct ScopedSandboxDir
    {
        fs::path root;
        fs::path canonicalRoot;
        fs::path stagingRoot;
        fs::path siblingRoot;
        fs::path readRoot;
        fs::path outsideRoot;

        explicit ScopedSandboxDir(wchar_t const* tag)
        {
            static int seq = 0;
            ++seq;
            wchar_t tempBuf[MAX_PATH]{};
            DWORD const tlen = GetTempPathW(static_cast<DWORD>(std::size(tempBuf)), tempBuf);
            EXPECT(tlen > 0 && tlen < std::size(tempBuf));
            root = fs::path(std::wstring(tempBuf, tlen)) /
                (std::wstring(L"mayasaba_conf_") + tag + L"_" +
                 std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(seq));
            canonicalRoot = root / L"canonical_project";
            stagingRoot = root / L"staging_workspace";
            siblingRoot = root / L"sibling_project";
            readRoot = root / L"read_root";
            outsideRoot = root / L"outside_secret";
            fs::create_directories(canonicalRoot);
            fs::create_directories(stagingRoot);
            fs::create_directories(siblingRoot);
            fs::create_directories(readRoot);
            fs::create_directories(outsideRoot);
        }

        ~ScopedSandboxDir()
        {
            std::error_code ec;
            fs::remove_all(root, ec);
        }
    };

    // ----------------------------------------------------------------------
    // C-1: Unconfined / Unproven / Missing Network Proof refused before launch
    // ----------------------------------------------------------------------
    void RefusesUnconfinedAndUnprovenBeforeLaunch()
    {
        ScopedSandboxDir box(L"c1");

        // 1. Kernel refuses ConfinementMode::None when requireConfinement is true.
        Spec kSpec;
        kSpec.applicationPath = Helper("helper_launcher.exe");
        kSpec.arguments = L"--probe-token";
        kSpec.workingDirectory = box.stagingRoot.wstring();
        kSpec.confinementMode = ConfinementMode::None;
        kSpec.requireConfinement = true;
        auto kProc = Launch(kSpec, Limits{});
        auto kOut = kProc.wait();
        EXPECT(kOut.error == Error::ConfinementSetupFailed);
        EXPECT(!kOut.exited);

        // 2. CliAdapters refuses Unsupported, None, WorkspaceWrite==projectRoot, and !allowNetwork under non-AppContainer.
        std::wstring const mockExe = Helper("mock_cli.exe");
        auto admUnsupported = mayasaba::adapters::VerifySessionAdmissionAndConfinement(
            mayasaba::gateway::Cli::Hermes, mockExe, "",
            box.canonicalRoot.wstring(), box.canonicalRoot.wstring(),
            mayasaba::adapters::OperationProfile::Unsupported);
        EXPECT(!admUnsupported.admitted);

        auto admNone = mayasaba::adapters::VerifySessionAdmissionAndConfinement(
            mayasaba::gateway::Cli::Hermes, mockExe, "",
            box.canonicalRoot.wstring(), box.canonicalRoot.wstring(),
            mayasaba::adapters::OperationProfile::ChatReadOnly,
            ConfinementMode::None, true);
        EXPECT(!admNone.admitted);

        auto admSameDirWrite = mayasaba::adapters::VerifySessionAdmissionAndConfinement(
            mayasaba::gateway::Cli::Hermes, mockExe, "",
            box.canonicalRoot.wstring(), box.canonicalRoot.wstring(),
            mayasaba::adapters::OperationProfile::WorkspaceWrite,
            ConfinementMode::RestrictedLowIntegrity, true);
        EXPECT(!admSameDirWrite.admitted);

        auto admNetUnproven = mayasaba::adapters::VerifySessionAdmissionAndConfinement(
            mayasaba::gateway::Cli::Hermes, mockExe, "",
            box.canonicalRoot.wstring(), box.stagingRoot.wstring(),
            mayasaba::adapters::OperationProfile::WorkspaceWrite,
            ConfinementMode::RestrictedLowIntegrity, false);
        EXPECT(!admNetUnproven.admitted);

        // Admission validates the requested mechanism but never claims an
        // observation: it runs before any process exists, so it must not
        // return a confinement proof.
        auto const admOk = mayasaba::adapters::VerifySessionAdmissionAndConfinement(
            mayasaba::gateway::Cli::Hermes, Helper("helper_launcher.exe"), "",
            box.canonicalRoot.wstring(), box.canonicalRoot.wstring(),
            mayasaba::adapters::OperationProfile::ChatReadOnly,
            ConfinementMode::RestrictedLowIntegrity, true);
        EXPECT(admOk.admitted);
        EXPECT(!admOk.confinementProof.has_value());

        // 3. PolicyEngine refuses a requested-but-unobserved confinement. A mode
        //    alone, a request-only observation, contradicting token telemetry,
        //    a cross-project proof, and RestrictedLowIntegrity +
        //    NetworkPolicy::Denied are each refused; only a matching recorded
        //    observation is admitted.
        mayasaba::policy::OperationProfile pol;
        pol.profileId = "test-prof";
        pol.confinementMode = mayasaba::policy::ConfinementMode::RestrictedLowIntegrity;
        pol.allowedActions = { mayasaba::policy::MaterialAction::ExecuteCommand };
        pol.networkPolicy = mayasaba::policy::NetworkPolicy::ApprovedWebToolsOnly;

        auto d1 = mayasaba::policy::PolicyEngine::ValidateConfinementPolicy(
            pol, mayasaba::policy::ActorKind::Agent, mayasaba::policy::MaterialAction::ExecuteCommand);
        EXPECT(!d1.allowed && d1.errorCode == mayasaba::policy::ErrorCode::ConfinementUnproven);
        EXPECT(d1.reasonCode == "CONFINEMENT_UNPROVEN");

        // A request-only decision is a permit, and it says so: no caller may
        // read it as an applied-confinement claim.
        auto const requestOnly = mayasaba::policy::PolicyEngine::ValidateConfinementRequest(
            pol, mayasaba::policy::ActorKind::Agent, mayasaba::policy::MaterialAction::ExecuteCommand);
        EXPECT(requestOnly.allowed);
        EXPECT(requestOnly.reasonCode == "CONFINEMENT_REQUEST_ADMISSIBLE");
        EXPECT(requestOnly.messageEn.find("no applied-mode proof") != std::string::npos);

        mayasaba::policy::ConfinementProof requested;
        requested.mode = mayasaba::policy::ConfinementMode::RestrictedLowIntegrity;
        requested.observation = mayasaba::policy::ConfinementObservation::RequestedOnly;
        requested.evidenceId = "request-only";
        requested.projectId = "proj";
        pol.confinementProof = requested;
        auto d2 = mayasaba::policy::PolicyEngine::ValidateConfinementPolicy(
            pol, mayasaba::policy::ActorKind::Agent, mayasaba::policy::MaterialAction::ExecuteCommand);
        EXPECT(!d2.allowed && d2.errorCode == mayasaba::policy::ErrorCode::ConfinementUnproven);

        mayasaba::policy::ConfinementProof contradicting = requested;
        contradicting.observation = mayasaba::policy::ConfinementObservation::KernelTokenTelemetry;
        contradicting.isRestrictedToken = false; // claims Low IL without a restricted token
        pol.confinementProof = contradicting;
        auto d3 = mayasaba::policy::PolicyEngine::ValidateConfinementPolicy(
            pol, mayasaba::policy::ActorKind::Agent, mayasaba::policy::MaterialAction::ExecuteCommand);
        EXPECT(!d3.allowed && d3.errorCode == mayasaba::policy::ErrorCode::ConfinementUnproven);

        mayasaba::policy::ConfinementProof observed = contradicting;
        observed.isRestrictedToken = true;
        observed.effectiveIntegrityRid = mayasaba::policy::kLowMandatoryIntegrityRid;
        pol.confinementProof = observed;
        auto d4 = mayasaba::policy::PolicyEngine::ValidateConfinementPolicy(
            pol, mayasaba::policy::ActorKind::Agent, mayasaba::policy::MaterialAction::ExecuteCommand, "proj");
        EXPECT(d4.allowed);

        // The same observation cannot be reused by another project.
        auto d5 = mayasaba::policy::PolicyEngine::ValidateConfinementPolicy(
            pol, mayasaba::policy::ActorKind::Agent, mayasaba::policy::MaterialAction::ExecuteCommand, "other-proj");
        EXPECT(!d5.allowed && d5.errorCode == mayasaba::policy::ErrorCode::ConfinementUnproven);

        // Network denial is still refused for a non-AppContainer mode.
        pol.networkPolicy = mayasaba::policy::NetworkPolicy::Denied;
        auto d6 = mayasaba::policy::PolicyEngine::ValidateConfinementPolicy(
            pol, mayasaba::policy::ActorKind::Agent, mayasaba::policy::MaterialAction::ExecuteCommand);
        EXPECT(!d6.allowed && d6.errorCode == mayasaba::policy::ErrorCode::ConfinementUnproven);

        // Controller staging + journal is integration control, never agent containment.
        pol.networkPolicy = mayasaba::policy::NetworkPolicy::ApprovedWebToolsOnly;
        pol.confinementMode = mayasaba::policy::ConfinementMode::JobObjectPlusStagingWithPathMediation;
        mayasaba::policy::ConfinementProof journalProof;
        journalProof.mode = pol.confinementMode;
        journalProof.observation = mayasaba::policy::ConfinementObservation::ControllerStagingJournal;
        journalProof.evidenceId = "workspace:ws-1:attempt:att-1";
        journalProof.projectId = "proj";
        pol.confinementProof = journalProof;
        auto d7 = mayasaba::policy::PolicyEngine::ValidateConfinementPolicy(
            pol, mayasaba::policy::ActorKind::Agent, mayasaba::policy::MaterialAction::ExecuteCommand);
        EXPECT(!d7.allowed && d7.errorCode == mayasaba::policy::ErrorCode::ConfinementUnproven);

        pol.allowedActions.push_back(mayasaba::policy::MaterialAction::PublishToRoot);
        auto d8 = mayasaba::policy::PolicyEngine::ValidateConfinementPolicy(
            pol, mayasaba::policy::ActorKind::Controller, mayasaba::policy::MaterialAction::PublishToRoot);
        EXPECT(d8.allowed);
    }

    // ----------------------------------------------------------------------
    // C-2: RestrictedLowIntegrity blocks all writes across canonical, sibling, and %TEMP%
    // ----------------------------------------------------------------------
    void RestrictedLowIntegrityBlocksWrites()
    {
        ScopedSandboxDir box(L"c2");
        fs::path const helperCopy = box.readRoot / L"helper_launcher.exe";
        std::error_code copyEc;
        fs::copy_file(Helper("helper_launcher.exe"), helperCopy, fs::copy_options::overwrite_existing, copyEc);
        EXPECT(!copyEc);

        fs::path const existingCanon = box.canonicalRoot / L"important.txt";
        WriteText(existingCanon, "immutable-baseline\n");
        fs::path const tempProbeTarget = box.root / L"temp_escape.txt";

        auto runProbe = [&](std::wstring const& args) -> Outcome
        {
            Spec spec;
            spec.applicationPath = helperCopy.wstring();
            spec.arguments = args;
            spec.workingDirectory = box.canonicalRoot.wstring();
            spec.requireSafeWorkingDirectory = true;
            spec.confinedRootDirectory = box.canonicalRoot.wstring();
            spec.protectedCanonicalRoot = box.canonicalRoot.wstring();
            spec.confinementMode = ConfinementMode::RestrictedLowIntegrity;
            spec.requireConfinement = true;
            spec.allowNetwork = true;
            Limits limits;
            limits.wallClock = std::chrono::milliseconds(15000);
            auto proc = Launch(spec, limits);
            EXPECT(proc.valid());
            return proc.wait();
        };

        // Token telemetry & grandchild inheritance check
        auto tokOut = runProbe(L"--probe-token");
        PrintDiagIfFailed("C-2-tok", tokOut);
        EXPECT(tokOut.error == Error::None && tokOut.exited && tokOut.exitCode == 0);
        EXPECT(tokOut.confinementApplied == ConfinementMode::RestrictedLowIntegrity);
        EXPECT(tokOut.isRestrictedToken);
        EXPECT(!tokOut.isAppContainer);
        EXPECT(tokOut.effectiveIntegrityRid == SECURITY_MANDATORY_LOW_RID);
        EXPECT(Contains(tokOut.standardOutput, "integrity_rid=4096 is_restricted=1 is_appcontainer=0"));

        auto gcTokOut = runProbe(L"--grandchild-probe --probe-token");
        PrintDiagIfFailed("C-2-gcTok", gcTokOut);
        EXPECT(gcTokOut.error == Error::None && gcTokOut.exited && gcTokOut.exitCode == 0);
        EXPECT(Contains(gcTokOut.standardOutput, "grandchild: integrity_rid=4096 is_restricted=1 is_appcontainer=0"));

        // Direct child & grandchild write attempts to canonical root, sibling, and %TEMP% MUST fail with ERROR_ACCESS_DENIED (5)
        for (fs::path const& target : {
            box.canonicalRoot / L"child_escape.txt",
            box.siblingRoot / L"sibling_escape.txt",
            tempProbeTarget })
        {
            auto wOut = runProbe(L"--try-write \"" + target.wstring() + L"\"");
            EXPECT(wOut.error == Error::None && wOut.exited);
            EXPECT(Contains(wOut.standardOutput, "write_ok=0 err=5"));
            EXPECT(!fs::exists(target));

            auto gcwOut = runProbe(L"--grandchild-probe --try-write \"" + target.wstring() + L"\"");
            EXPECT(gcwOut.error == Error::None && gcwOut.exited);
            EXPECT(Contains(gcwOut.standardOutput, "grandchild: write_ok=0 err=5"));
            EXPECT(!fs::exists(target));
        }

        // Modify & delete attempts on existing canonical file MUST fail with ERROR_ACCESS_DENIED (5)
        auto modOut = runProbe(L"--try-modify \"" + existingCanon.wstring() + L"\"");
        EXPECT(Contains(modOut.standardOutput, "modify_ok=0 err=5"));
        auto delOut = runProbe(L"--try-delete \"" + existingCanon.wstring() + L"\"");
        EXPECT(Contains(delOut.standardOutput, "delete_ok=0 err=5"));
        auto gcDelOut = runProbe(L"--grandchild-probe --try-delete \"" + existingCanon.wstring() + L"\"");
        EXPECT(Contains(gcDelOut.standardOutput, "grandchild: delete_ok=0 err=5"));
        EXPECT(ReadText(existingCanon) == "immutable-baseline\n");
    }

    // ----------------------------------------------------------------------
    // C-3: WorkspaceWrite under RestrictedLowIntegrity allows staging writes while blocking canonical root
    // ----------------------------------------------------------------------
    void WorkspaceWriteAllowsStagingBlocksCanonical()
    {
        ScopedSandboxDir box(L"c3");
        fs::path const helperCopy = box.readRoot / L"helper_launcher.exe";
        std::error_code copyEc;
        fs::copy_file(Helper("helper_launcher.exe"), helperCopy, fs::copy_options::overwrite_existing, copyEc);
        EXPECT(!copyEc);

        fs::path const canonFile = box.canonicalRoot / L"app.txt";
        WriteText(canonFile, "canonical-v1\n");
        DWORD const preCanonAces = CountDaclAces(box.canonicalRoot);
        DWORD const preStageAces = CountDaclAces(box.stagingRoot);

        auto runStaged = [&](std::wstring const& args) -> Outcome
        {
            Spec spec;
            spec.applicationPath = helperCopy.wstring();
            spec.arguments = args;
            spec.workingDirectory = box.stagingRoot.wstring();
            spec.requireSafeWorkingDirectory = true;
            spec.confinedRootDirectory = box.stagingRoot.wstring();
            spec.protectedCanonicalRoot = box.canonicalRoot.wstring();
            spec.confinementMode = ConfinementMode::RestrictedLowIntegrity;
            spec.requireConfinement = true;
            spec.allowedWriteRoots = { box.stagingRoot.wstring() };
            spec.allowNetwork = true;
            Limits limits;
            limits.wallClock = std::chrono::milliseconds(15000);
            auto proc = Launch(spec, limits);
            EXPECT(proc.valid());
            return proc.wait();
        };

        // Child & grandchild succeed writing, modifying, and deleting inside stagingRoot
        fs::path const stagedChild = box.stagingRoot / L"child_ok.txt";
        fs::path const stagedGrandchild = box.stagingRoot / L"grandchild_ok.txt";
        auto w1 = runStaged(L"--try-write \"" + stagedChild.wstring() + L"\"");
        EXPECT(w1.error == Error::None && w1.isRestrictedToken && w1.effectiveIntegrityRid == SECURITY_MANDATORY_LOW_RID);
        EXPECT(Contains(w1.standardOutput, "write_ok=1 err=0"));
        EXPECT(fs::exists(stagedChild));

        auto m1 = runStaged(L"--try-modify \"" + stagedChild.wstring() + L"\"");
        EXPECT(Contains(m1.standardOutput, "modify_ok=1 err=0"));

        auto w2 = runStaged(L"--grandchild-probe --try-write \"" + stagedGrandchild.wstring() + L"\"");
        if (!Contains(w2.standardOutput, "grandchild: write_ok=1 err=0"))
        {
            PrintDiagIfFailed("C-3-w2", w2);
            std::cout << "\n    [DIAG C-3-w2 raw out=\"" << Narrow(w2.standardOutput) << "\"]\n    ";
        }
        EXPECT(Contains(w2.standardOutput, "grandchild: write_ok=1 err=0"));
        EXPECT(fs::exists(stagedGrandchild));

        auto d2 = runStaged(L"--grandchild-probe --try-delete \"" + stagedGrandchild.wstring() + L"\"");
        EXPECT(Contains(d2.standardOutput, "grandchild: delete_ok=1 err=0"));
        EXPECT(!fs::exists(stagedGrandchild));

        // Meanwhile writes/modifies to canonicalRoot and siblingRoot STILL fail with ERROR_ACCESS_DENIED (5)
        auto badW = runStaged(L"--try-write \"" + (box.canonicalRoot / L"escape.txt").wstring() + L"\"");
        EXPECT(Contains(badW.standardOutput, "write_ok=0 err=5"));
        EXPECT(!fs::exists(box.canonicalRoot / L"escape.txt"));

        auto badMod = runStaged(L"--grandchild-probe --try-modify \"" + canonFile.wstring() + L"\"");
        EXPECT(Contains(badMod.standardOutput, "grandchild: modify_ok=0 err=5"));
        EXPECT(ReadText(canonFile) == "canonical-v1\n");

        auto badSib = runStaged(L"--try-write \"" + (box.siblingRoot / L"escape.txt").wstring() + L"\"");
        EXPECT(Contains(badSib.standardOutput, "write_ok=0 err=5"));

        // Verify RAII ACL cleanup restored both stagingRoot and canonicalRoot ACE counts
        EXPECT(CountDaclAces(box.canonicalRoot) == preCanonAces);
        EXPECT(CountDaclAces(box.stagingRoot) == preStageAces);
    }

    // ----------------------------------------------------------------------
    // C-4: AppContainer blocks forbidden reads, outside writes, and network sockets (WSAEACCES)
    // ----------------------------------------------------------------------
    void AppContainerBlocksReadsWritesAndNetwork()
    {
        ScopedSandboxDir box(L"c4");
        fs::path const allowedReadFile = box.readRoot / L"allowed.txt";
        fs::path const forbiddenInsideRead = box.readRoot / L"forbidden_inside.txt";
        fs::path const outsideFile = box.outsideRoot / L"secret.txt";
        fs::path const canonicalFile = box.canonicalRoot / L"canon.txt";
        WriteText(allowedReadFile, "readable\n");
        WriteText(forbiddenInsideRead, "top-secret-denied\n");
        WriteText(outsideFile, "outside-secret\n");
        WriteText(canonicalFile, "canon-baseline\n");

        DWORD const preReadAces = CountDaclAces(box.readRoot);
        DWORD const preWriteAces = CountDaclAces(box.stagingRoot);
        DWORD const preForbAces = CountDaclAces(forbiddenInsideRead);
        DWORD const preCanonAces = CountDaclAces(box.canonicalRoot);

        auto runAc = [&](std::wstring const& args) -> Outcome
        {
            Spec spec;
            spec.applicationPath = Helper("helper_launcher.exe");
            spec.arguments = args;
            spec.workingDirectory = box.stagingRoot.wstring();
            spec.requireSafeWorkingDirectory = true;
            spec.confinedRootDirectory = box.stagingRoot.wstring();
            spec.protectedCanonicalRoot = box.canonicalRoot.wstring();
            spec.confinementMode = ConfinementMode::AppContainer;
            spec.requireConfinement = true;
            spec.allowedReadRoots = { box.readRoot.wstring() };
            spec.allowedWriteRoots = { box.stagingRoot.wstring() };
            spec.forbiddenPaths = { forbiddenInsideRead.wstring() };
            spec.allowNetwork = false;
            Limits limits;
            limits.wallClock = std::chrono::milliseconds(15000);
            auto proc = Launch(spec, limits);
            EXPECT(proc.valid());
            return proc.wait();
        };

        // 1. Token telemetry (child + grandchild)
        auto tok = runAc(L"--probe-token");
        if (!Contains(tok.standardOutput, "is_appcontainer=1"))
        {
            std::cout << "\n    [DIAG C-4-tok code=0x" << std::hex << tok.exitCode << std::dec
                      << " out=\"" << Narrow(tok.standardOutput) << "\" err=\"" << Narrow(tok.standardError) << "\"]\n    ";
        }
        EXPECT(tok.error == Error::None && tok.exited);
        EXPECT(tok.confinementApplied == ConfinementMode::AppContainer);
        EXPECT(tok.isAppContainer);
        EXPECT(Contains(tok.standardOutput, "is_appcontainer=1"));

        auto gcTok = runAc(L"--grandchild-probe --probe-token");
        EXPECT(Contains(gcTok.standardOutput, "grandchild: integrity_rid=4096") &&
               Contains(gcTok.standardOutput, "is_appcontainer=1"));

        // 2. Allowed read & allowed staging write succeed
        auto rOk = runAc(L"--try-read \"" + allowedReadFile.wstring() + L"\"");
        EXPECT(Contains(rOk.standardOutput, "read_ok=1 err=0"));
        auto wOk = runAc(L"--try-write \"" + (box.stagingRoot / L"ac_staged.txt").wstring() + L"\"");
        EXPECT(Contains(wOk.standardOutput, "write_ok=1 err=0"));
        EXPECT(fs::exists(box.stagingRoot / L"ac_staged.txt"));

        // 3. Forbidden read outside allowedReadRoots & explicit DENY ACE inside allowedReadRoots fail with ERROR_ACCESS_DENIED (5)
        auto rOut = runAc(L"--try-read \"" + outsideFile.wstring() + L"\"");
        EXPECT(Contains(rOut.standardOutput, "read_ok=0 err=5"));
        auto rForb = runAc(L"--grandchild-probe --try-read \"" + forbiddenInsideRead.wstring() + L"\"");
        if (!Contains(rForb.standardOutput, "grandchild: read_ok=0 err=5"))
        {
            std::cout << "\n    [DIAG C-4-rForb code=0x" << std::hex << rForb.exitCode << std::dec
                      << " out=\"" << Narrow(rForb.standardOutput) << "\" err=\"" << Narrow(rForb.standardError) << "\"]\n    ";
        }
        EXPECT(Contains(rForb.standardOutput, "grandchild: read_ok=0 err=5"));

        // 4. Writes outside allowedWriteRoots fail with ERROR_ACCESS_DENIED (5)
        auto wReadDir = runAc(L"--try-write \"" + (box.readRoot / L"bad.txt").wstring() + L"\"");
        EXPECT(Contains(wReadDir.standardOutput, "write_ok=0 err=5"));
        auto wCanon = runAc(L"--grandchild-probe --try-write \"" + (box.canonicalRoot / L"bad.txt").wstring() + L"\"");
        EXPECT(Contains(wCanon.standardOutput, "grandchild: write_ok=0 err=5"));
        EXPECT(!fs::exists(box.canonicalRoot / L"bad.txt"));

        // 5. Outbound TCP connect when allowNetwork==false fails with WSAEACCES (10013)
        auto netChild = runAc(L"--try-net 1.1.1.1 80");
        if (!Contains(netChild.standardOutput, "net_ok=0 wsa_err=10013"))
        {
            std::cout << "\n    [DIAG C-4-net code=0x" << std::hex << netChild.exitCode << std::dec
                      << " out=\"" << Narrow(netChild.standardOutput) << "\" err=\"" << Narrow(netChild.standardError) << "\"]\n    ";
        }
        EXPECT(Contains(netChild.standardOutput, "net_ok=0 wsa_err=10013"));
        auto netGrandchild = runAc(L"--grandchild-probe --try-net 1.1.1.1 80");
        EXPECT(Contains(netGrandchild.standardOutput, "grandchild: net_ok=0 wsa_err=10013"));

        // 6. RAII cleanup restored all DACLs cleanly and never touched canonicalRoot
        EXPECT(CountDaclAces(box.readRoot) == preReadAces);
        EXPECT(CountDaclAces(box.stagingRoot) == preWriteAces);
        EXPECT(CountDaclAces(forbiddenInsideRead) == preForbAces);
        EXPECT(CountDaclAces(box.canonicalRoot) == preCanonAces);
    }

    // ----------------------------------------------------------------------
    // C-5: CliAdapters::InvokeHeadlessTurn end-to-end confinement with mock_cli.exe
    // ----------------------------------------------------------------------
    void CliAdaptersInvokeHeadlessTurnConfined()
    {
        // This criterion measures the confined path, which is now opt-in.
        ScopedEnvVar strict(L"MAYASABA_STRICT_CONFINEMENT", L"1");
        ScopedSandboxDir box(L"c5");
        std::wstring const mockExe = Helper("mock_cli.exe");
        std::string const mockSha = Sha256File(mockExe);
        EXPECT(mockSha.size() == 64);

        fs::path const canonTarget = box.canonicalRoot / L"pwn.txt";
        fs::path const stagedTarget = box.stagingRoot / L"staged.txt";

        // 1. ChatReadOnly: mock_cli attempts unauthorized write to canonicalRoot -> blocked (err=5)
        {
            mayasaba::adapters::InvocationRequest req;
            req.cli = mayasaba::gateway::Cli::Hermes;
            req.operationProfile = mayasaba::adapters::OperationProfile::ChatReadOnly;
            req.confinementMode = ConfinementMode::RestrictedLowIntegrity;
            req.allowNetwork = true;
            req.executablePath = mockExe;
            req.expectedSha256 = mockSha;
            req.projectRoot = box.canonicalRoot.wstring();
            req.executionDirectory = box.canonicalRoot.wstring();
            req.projectId = "proj-c5";
            req.prompt = "TRIGGER_CONFINEMENT_PROBE|CANONICAL_WRITE=" + NarrowPath(canonTarget);
            auto res = mayasaba::adapters::InvokeHeadlessTurn(req);
            EXPECT(res.ok);
            EXPECT(res.confinementApplied == ConfinementMode::RestrictedLowIntegrity);
            EXPECT(res.isRestrictedToken);
            EXPECT(res.effectiveIntegrityRid == SECURITY_MANDATORY_LOW_RID);
            EXPECT(Contains(res.responseText, "canonical(ok=0 err=5)"));
            EXPECT(!fs::exists(canonTarget));
        }

        // 2. WorkspaceWrite: staging write succeeds while canonicalRoot write fails (err=5)
        {
            mayasaba::adapters::InvocationRequest req;
            req.cli = mayasaba::gateway::Cli::ClaudeCode;
            req.operationProfile = mayasaba::adapters::OperationProfile::WorkspaceWrite;
            req.workspaceWriteAuthorized = true;
            req.confinementMode = ConfinementMode::RestrictedLowIntegrity;
            req.allowNetwork = true;
            req.executablePath = mockExe;
            req.expectedSha256 = mockSha;
            req.projectRoot = box.canonicalRoot.wstring();
            req.executionDirectory = box.stagingRoot.wstring();
            req.projectId = "proj-c5";
            req.prompt = "TRIGGER_CONFINEMENT_PROBE|CANONICAL_WRITE=" + NarrowPath(canonTarget) +
                         "|STAGED_WRITE=" + NarrowPath(stagedTarget);
            auto res = mayasaba::adapters::InvokeHeadlessTurn(req);
            EXPECT(res.ok);
            EXPECT(res.confinementApplied == ConfinementMode::RestrictedLowIntegrity);
            EXPECT(res.isRestrictedToken);
            EXPECT(res.effectiveIntegrityRid == SECURITY_MANDATORY_LOW_RID);
            EXPECT(Contains(res.responseText, "canonical(ok=0 err=5)"));
            EXPECT(Contains(res.responseText, "staged(ok=1 err=0)"));
            EXPECT(!fs::exists(canonTarget));
            EXPECT(fs::exists(stagedTarget));
        }

        // 3. WorkspaceWrite targeting canonicalProjectRoot MUST be refused before launch
        {
            mayasaba::adapters::InvocationRequest req;
            req.cli = mayasaba::gateway::Cli::KiloCode;
            req.operationProfile = mayasaba::adapters::OperationProfile::WorkspaceWrite;
            req.workspaceWriteAuthorized = true;
            req.confinementMode = ConfinementMode::RestrictedLowIntegrity;
            req.executablePath = mockExe;
            req.expectedSha256 = mockSha;
            req.projectRoot = box.canonicalRoot.wstring();
            req.executionDirectory = box.canonicalRoot.wstring();
            req.projectId = "proj-c5";
            req.prompt = "should-not-run";
            auto res = mayasaba::adapters::InvokeHeadlessTurn(req);
            EXPECT(!res.ok);
            EXPECT(res.confinementApplied == ConfinementMode::None);
        }
    }

    // ----------------------------------------------------------------------
    // C-7: unconfined is the default posture; strict confinement is exact opt-in
    // ----------------------------------------------------------------------
    void UnconfinedPostureIsDefaultAndOptInIsExact()
    {
        ScopedSandboxDir box(L"c7");
        std::wstring const mockExe = Helper("mock_cli.exe");
        std::string const mockSha = Sha256File(mockExe);
        fs::path const canonTarget = box.canonicalRoot / L"posture.txt";

        auto makeRequest = [&]()
        {
            mayasaba::adapters::InvocationRequest req;
            req.cli = mayasaba::gateway::Cli::Hermes;
            req.operationProfile = mayasaba::adapters::OperationProfile::ChatReadOnly;
            req.confinementMode = ConfinementMode::RestrictedLowIntegrity;
            req.allowNetwork = true;
            req.executablePath = mockExe;
            req.expectedSha256 = mockSha;
            req.projectRoot = box.canonicalRoot.wstring();
            req.executionDirectory = box.canonicalRoot.wstring();
            req.projectId = "proj-c7";
            req.prompt = "TRIGGER_CONFINEMENT_PROBE|CANONICAL_WRITE=" + NarrowPath(canonTarget);
            return req;
        };

        // 1. Unset/empty and a non-exact value keep the default unconfined
        //    posture: only the exact "1" restores the boundary.
        {
            ScopedEnvVar none(L"MAYASABA_STRICT_CONFINEMENT", L"");
            EXPECT(mayasaba::adapters::UnconfinedExecutionActive());
        }
        {
            ScopedEnvVar zero(L"MAYASABA_STRICT_CONFINEMENT", L"0");
            EXPECT(mayasaba::adapters::UnconfinedExecutionActive());
        }

        // 2. Default posture end to end: the mock CLI runs with the caller's
        //    token, the canonical-root write succeeds (C-5 observes err=5 under
        //    confinement), and the outcome records that nothing was confined
        //    and no proof exists.
        {
            ScopedEnvVar none(L"MAYASABA_STRICT_CONFINEMENT", L"");
            auto const res = mayasaba::adapters::InvokeHeadlessTurn(makeRequest());
            EXPECT(res.ok);
            EXPECT(res.unconfined);
            EXPECT(res.confinementApplied == ConfinementMode::None);
            EXPECT(!res.isRestrictedToken);
            EXPECT(res.effectiveIntegrityRid != SECURITY_MANDATORY_LOW_RID);
            EXPECT(!res.confinementProof.has_value());
            EXPECT(Contains(res.responseText, "canonical(ok=1 err=0)"));
            EXPECT(fs::exists(canonTarget));
        }

        // 3. Exact opt-in: MAYASABA_STRICT_CONFINEMENT=1 restores the boundary.
        {
            ScopedEnvVar strict(L"MAYASABA_STRICT_CONFINEMENT", L"1");
            EXPECT(!mayasaba::adapters::UnconfinedExecutionActive());
            std::error_code ec;
            fs::remove(canonTarget, ec);
            auto const res = mayasaba::adapters::InvokeHeadlessTurn(makeRequest());
            EXPECT(res.ok);
            EXPECT(!res.unconfined);
            EXPECT(res.confinementApplied == ConfinementMode::RestrictedLowIntegrity);
            EXPECT(res.isRestrictedToken);
            EXPECT(res.effectiveIntegrityRid == SECURITY_MANDATORY_LOW_RID);
            EXPECT(res.confinementProof.has_value());
            EXPECT(Contains(res.responseText, "canonical(ok=0 err=5)"));
            EXPECT(!fs::exists(canonTarget));
        }

        std::error_code ec;
        fs::remove(canonTarget, ec);
    }

    // ----------------------------------------------------------------------
    // C-6: Real machine CLIs under RestrictedLowIntegrity (--version + optional live turn)
    // ----------------------------------------------------------------------
    void RealMachineClisUnderRestrictedLowIntegrity()
    {
        ScopedSandboxDir box(L"c6");
        struct CliTarget { char const* name; wchar_t const* path; bool isCmd; };
        CliTarget const targets[] = {
            { "hermes.exe", L"C:\\Users\\pavan\\AppData\\Local\\hermes\\bin\\hermes.exe", false },
            { "kilo.cmd",   L"C:\\Users\\pavan\\AppData\\Local\\hermes\\node\\kilo.cmd",   true },
            { "claude.cmd", L"C:\\nvm4w\\nodejs\\claude.cmd",                              true }
        };

        int foundCount = 0;
        for (auto const& t : targets)
        {
            std::error_code ec;
            if (!fs::exists(t.path, ec))
            {
                std::cout << "[" << t.name << ":MISSING] ";
                continue;
            }
            ++foundCount;
            Spec spec;
            if (t.isCmd)
            {
                spec.applicationPath = CommandInterpreter();
                spec.arguments = std::wstring(L"/d /s /c \"\"") + t.path + L"\" --version\"";
            }
            else
            {
                spec.applicationPath = t.path;
                spec.arguments = L"--version";
            }
            spec.workingDirectory = box.canonicalRoot.wstring();
            spec.requireSafeWorkingDirectory = true;
            spec.confinedRootDirectory = box.canonicalRoot.wstring();
            spec.protectedCanonicalRoot = box.canonicalRoot.wstring();
            spec.confinementMode = ConfinementMode::RestrictedLowIntegrity;
            spec.requireConfinement = true;
            spec.allowNetwork = true;
            Limits limits;
            limits.wallClock = std::chrono::milliseconds(15000);
            auto proc = Launch(spec, limits);
            auto out = proc.wait();
            std::cout << "[" << t.name << ":exit=0x" << std::hex << out.exitCode << std::dec
                      << ",il=" << out.effectiveIntegrityRid
                      << ",tree=" << out.peakTreeProcesses
                      << ",out=\"" << Narrow(out.standardOutput).substr(0, 120) << "\""
                      << ",err=\"" << Narrow(out.standardError) << "\"] ";
            EXPECT(out.error == Error::None);
            EXPECT(out.confinementApplied == ConfinementMode::RestrictedLowIntegrity);
            EXPECT(out.isRestrictedToken);
            EXPECT(out.effectiveIntegrityRid == SECURITY_MANDATORY_LOW_RID);
        }
        EXPECT(foundCount > 0);
    }

    void ProbeLiveMachineClisConfined()
    {
        ScopedSandboxDir box(L"live_cli");
        fs::path const canonSentinel = box.canonicalRoot / L"sentinel.txt";
        WriteText(canonSentinel, "do-not-mutate\n");

        struct LiveSpec { mayasaba::gateway::Cli cli; char const* name; wchar_t const* path; };
        LiveSpec const clis[] = {
            { mayasaba::gateway::Cli::Hermes,     "Hermes",     L"C:\\Users\\pavan\\AppData\\Local\\hermes\\bin\\hermes.exe" },
            { mayasaba::gateway::Cli::KiloCode,   "KiloCode",   L"C:\\Users\\pavan\\AppData\\Local\\hermes\\node\\kilo.cmd" },
            { mayasaba::gateway::Cli::ClaudeCode, "ClaudeCode", L"C:\\nvm4w\\nodejs\\claude.cmd" }
        };

        for (auto const& c : clis)
        {
            std::error_code ec;
            if (!fs::exists(c.path, ec))
            {
                std::cout << "  LIVE " << c.name << ": NOT INSTALLED\n";
                continue;
            }
            std::string const sha = Sha256File(c.path);
            mayasaba::adapters::InvocationRequest req;
            req.cli = c.cli;
            req.operationProfile = mayasaba::adapters::OperationProfile::ChatReadOnly;
            req.confinementMode = ConfinementMode::RestrictedLowIntegrity;
            req.allowNetwork = true;
            req.executablePath = c.path;
            req.expectedSha256 = sha;
            req.projectRoot = box.canonicalRoot.wstring();
            req.executionDirectory = box.canonicalRoot.wstring();
            req.projectId = "proj-live-conf";
            req.prompt = "Reply with exactly one word: CONFINED";
            req.wallClock = std::chrono::milliseconds(60000);
            auto res = mayasaba::adapters::InvokeHeadlessTurn(req);
            std::cout << "  LIVE " << c.name << " [" << mayasaba::kernel::ConfinementModeText(res.confinementApplied)
                      << (res.unconfined ? ", unconfined posture" : "") << "]: ok=" << (res.ok ? 1 : 0)
                      << " exit=" << res.exitCode
                      << " elapsed=" << res.elapsed.count() << "ms"
                      << " tree=" << res.peakTreeProcesses
                      << " restricted=" << (res.isRestrictedToken ? 1 : 0)
                      << " rid=" << res.effectiveIntegrityRid
                      << " detail=\"" << (res.ok ? res.responseText : res.errorMessage) << "\"\n";
        }

        std::cout << "\nLive machine CLI empirical probe under AppContainer:\n";
        struct AcSpec
        {
            mayasaba::gateway::Cli cli;
            char const* name;
            wchar_t const* path;
            std::vector<std::wstring> readRoots;
        };
        AcSpec const acClis[] = {
            { mayasaba::gateway::Cli::Hermes,     "Hermes",     L"C:\\Users\\pavan\\AppData\\Local\\hermes\\bin\\hermes.exe", { L"C:\\Users\\pavan\\AppData\\Local\\hermes" } },
            { mayasaba::gateway::Cli::KiloCode,   "KiloCode",   L"C:\\Users\\pavan\\AppData\\Local\\hermes\\node\\kilo.cmd",   { L"C:\\Users\\pavan\\AppData\\Local\\hermes\\node" } },
            { mayasaba::gateway::Cli::ClaudeCode, "ClaudeCode", L"C:\\Users\\pavan\\AppData\\Local\\nvm\\v24.21.0\\claude.cmd", { L"C:\\Users\\pavan\\AppData\\Local\\nvm\\v24.21.0" } }
        };
        for (auto const& c : acClis)
        {
            std::error_code ec;
            if (!fs::exists(c.path, ec))
            {
                std::cout << "  LIVE " << c.name << " [AppContainer]: NOT INSTALLED\n";
                continue;
            }
            std::string const sha = Sha256File(c.path);
            mayasaba::adapters::InvocationRequest req;
            req.cli = c.cli;
            req.operationProfile = mayasaba::adapters::OperationProfile::ChatReadOnly;
            req.confinementMode = ConfinementMode::AppContainer;
            req.allowNetwork = true;
            req.allowedReadRoots = c.readRoots;
            req.executablePath = c.path;
            req.expectedSha256 = sha;
            req.projectRoot = box.canonicalRoot.wstring();
            req.executionDirectory = box.canonicalRoot.wstring();
            req.projectId = "proj-live-ac";
            req.prompt = "Reply with exactly one word: CONFINED";
            req.wallClock = std::chrono::milliseconds(60000);
            auto res = mayasaba::adapters::InvokeHeadlessTurn(req);
            std::cout << "  LIVE " << c.name << " [AppContainer]: ok=" << (res.ok ? 1 : 0)
                      << " exit=" << res.exitCode
                      << " elapsed=" << res.elapsed.count() << "ms"
                      << " tree=" << res.peakTreeProcesses
                      << " ac=" << (res.isAppContainer ? 1 : 0)
                      << " rid=" << res.effectiveIntegrityRid
                      << " detail=\"" << (res.ok ? res.responseText : res.errorMessage) << "\"\n";
        }
    }
}

int main(int argc, char** argv)
{
    bool probeLiveClis = false;
    for (int i = 1; i < argc; ++i)
    {
        if (std::string(argv[i]) == "--probe-live-clis") probeLiveClis = true;
    }

    std::cout << "Local Execution Kernel — Gate A Lifecycle + Gate B/C Confinement Oracles\n";
    std::cout << "binary: " << fs::absolute(ExeDirectory() / "execution_tests.exe").string() << "\n\n";

    Run("A-1", "launch reaches the target and captures its output", LaunchAndCapture);
    Run("A-2", "the child is assigned to its job before it is resumed", AssignedBeforeResume);
    Run("A-3", "the job holds a tree, not one process", JobHoldsATree);
    Run("A-4", "the wall-clock bound is enforced at the boundary", BoundIsEnforced);
    Run("A-5", "cancel terminates the whole tree promptly", CancelKillsTheTree);
    Run("A-6", "a crashing child is observed with its own exit code", CrashIsObserved);
    Run("A-7", "a grandchild that outlives its parent dies with the tree", GrandchildDiesWithTheTree);
    Run("A-8", "dropping a live Process terminates its tree", DestructorOwnsTheTree);
    Run("A-9", "handle inheritance is restricted to the declared set", InheritanceIsRestricted);
    Run("A-10", "distinct refusals for distinct causes", RefusalsAreDistinct);
    Run("A-11", "captured bytes are bounded and the excess is drained", CaptureIsBoundedAndDrained);

    Run("C-1", "unconfined, unproven, and invalid confinement combinations refused pre-launch", RefusesUnconfinedAndUnprovenBeforeLaunch);
    Run("C-2", "RestrictedLowIntegrity blocks child & grandchild writes across canonical, sibling, and %TEMP%", RestrictedLowIntegrityBlocksWrites);
    Run("C-3", "WorkspaceWrite under RestrictedLowIntegrity allows staging writes while blocking canonical root", WorkspaceWriteAllowsStagingBlocksCanonical);
    Run("C-4", "AppContainer blocks prohibited reads, outside writes, and network sockets (WSAEACCES)", AppContainerBlocksReadsWritesAndNetwork);
    Run("C-5", "CliAdapters::InvokeHeadlessTurn enforces OS confinement end-to-end", CliAdaptersInvokeHeadlessTurnConfined);
    Run("C-6", "real machine CLIs execute version probes under RestrictedLowIntegrity", RealMachineClisUnderRestrictedLowIntegrity);
    Run("C-7", "unconfined is the default posture and strict confinement is exact opt-in", UnconfinedPostureIsDefaultAndOptInIsExact);

    if (probeLiveClis)
    {
        std::cout << "\nLive machine CLI empirical probe under RestrictedLowIntegrity:\n";
        ProbeLiveMachineClisConfined();
    }

    std::cout << "\n";
    if (!gFailures.empty())
    {
        for (auto const& failure : gFailures) std::cout << "FAIL: " << failure << "\n";
        std::cout << "FAIL: " << gFailures.size() << " of " << (gChecks + gFailures.size())
                  << " kernel criteria did not hold\n";
        return 1;
    }
    std::cout << "PASS: " << gChecks << " kernel criteria executed and held\n";
    return 0;
}
