// Milestone 4 Verification Suite: Task/DAG Engine, Workspace Manager,
// Policy Engine, Execution Confinement, and Handoff Machine #9.
//
// Proves against real Windows filesystem + Local Execution Kernel boundaries:
//   (a) Real ExecutionKernel::Launch running inside an isolated staging
//       workspace while leaving canonical project root untouched, followed by
//       Policy-gated B6 publication & concurrent-edit conflict protection.
//   (b) Policy Engine + Windows path / GetFinalPathNameByHandleW / real NTFS
//       directory junction / sibling-prefix / traversal / bypass-flag denials.
//   (c) Stale fencingVersion, revoked lease, and expired lease result rejection.
//   (d) DAG cycle rejection, dependency promotion, overlapping writeScope
//       serialization vs disjoint parallel task admission.
//   (e) Handoff #9 lease fencing, real kernel process cessation verification,
//       context/barrier proof (rejecting ACK-only), unhealthy-successor recovery,
//       timeout hold retention, and Stop/Closed guards.

#include "../Mayasaba/ExecutionKernel.h"
#include "../Mayasaba/HandoffManager.h"
#include "../Mayasaba/PolicyEngine.h"
#include "../Mayasaba/Sha256Hex.h"
#include "../Mayasaba/TaskDagEngine.h"
#include "../Mayasaba/WorkflowCoordinator.h"
#include "../Mayasaba/WorkspaceManager.h"

#include <windows.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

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
    using namespace mayasaba;

    int gPassed = 0;
    std::vector<std::string> gFailures;

    void RunTest(char const* id, char const* title, void (*fn)())
    {
        std::cout << "  [" << id << "] " << title << " ... " << std::flush;
        try
        {
            fn();
            ++gPassed;
            std::cout << "PASS\n";
        }
        catch (std::exception const& ex)
        {
            gFailures.push_back(std::string(id) + ": " + ex.what());
            std::cout << "FAIL: " << ex.what() << "\n";
        }
    }

    std::wstring CommandInterpreter()
    {
        wchar_t sysDir[MAX_PATH]{};
        UINT const len = GetSystemDirectoryW(sysDir, static_cast<UINT>(std::size(sysDir)));
        EXPECT(len > 0 && len < std::size(sysDir));
        return std::wstring(sysDir, len) + L"\\cmd.exe";
    }

    std::string ReadTextFile(fs::path const& path)
    {
        std::ifstream ifs(path, std::ios::binary);
        EXPECT(ifs.is_open());
        std::ostringstream oss;
        oss << ifs.rdbuf();
        return oss.str();
    }

    void WriteTextFile(fs::path const& path, std::string const& content)
    {
        fs::create_directories(path.parent_path());
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        EXPECT(ofs.is_open());
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        ofs.close();
        EXPECT(!ofs.fail());
    }

    struct ScopedTempSandbox
    {
        fs::path root;
        fs::path canonicalRoot;
        fs::path stagingBase;
        fs::path siblingProj2;
        fs::path outsideDir;

        explicit ScopedTempSandbox(std::wstring const& name)
        {
            wchar_t tempPath[MAX_PATH]{};
            DWORD const len = GetTempPathW(static_cast<DWORD>(std::size(tempPath)), tempPath);
            EXPECT(len > 0 && len < std::size(tempPath));
            DWORD const pid = GetCurrentProcessId();
            static unsigned long counter = 0;
            ++counter;
            root = fs::path(std::wstring(tempPath, len)) /
                (L"mayasaba_m4_" + name + L"_" + std::to_wstring(pid) + L"_" + std::to_wstring(counter));
            canonicalRoot = root / L"proj";
            siblingProj2 = root / L"proj2";
            stagingBase = root / L"staging";
            outsideDir = root / L"outside";

            fs::create_directories(canonicalRoot / L"src");
            fs::create_directories(canonicalRoot / L"docs");
            fs::create_directories(siblingProj2);
            fs::create_directories(stagingBase);
            fs::create_directories(outsideDir);
        }

        ~ScopedTempSandbox()
        {
            std::error_code ec;
            fs::remove_all(root, ec);
        }
    };

    policy::OperationProfile MakeValidProfile(
        std::wstring const& canonicalRoot,
        std::wstring const& stagingRoot,
        std::wstring const& writeScopeRoot,
        std::string const& projectId = "proj-1")
    {
        policy::OperationProfile profile;
        profile.profileId = "profile-task-exec-v1";
        profile.confinementMode = policy::ConfinementMode::RestrictedLowIntegrity;
        // A recorded observation, not an assertion: the proof names the mode,
        // the observation that established it, the durable evidence identity
        // and the project it belongs to. PolicyEngine re-checks all of them.
        policy::ConfinementProof proof;
        proof.mode = profile.confinementMode;
        proof.observation = policy::ConfinementObservation::KernelTokenTelemetry;
        proof.evidenceId = "test-kernel-launch:" + projectId;
        proof.projectId = projectId;
        proof.effectiveIntegrityRid = policy::kLowMandatoryIntegrityRid;
        proof.isRestrictedToken = true;
        proof.isAppContainer = false;
        profile.confinementProof = proof;
        profile.allowedActions = {
            policy::MaterialAction::ReadWorkspace,
            policy::MaterialAction::WriteWorkspace,
            policy::MaterialAction::ExecuteCommand,
            policy::MaterialAction::PublishToRoot
        };
        // RestrictedLowIntegrity cannot enforce OS network denial, and this
        // profile's tests are not about network policy.
        profile.networkPolicy = policy::NetworkPolicy::ApprovedWebToolsOnly;
        profile.allowedCapabilities = { "shell.build", "tool.edit" };
        profile.allowedReadRoots = { canonicalRoot, stagingRoot };
        profile.allowedWriteRoots = { writeScopeRoot };
        profile.forbidBypassFlags = true;
        profile.forbidModelOverrideFlags = true;
        profile.maxActiveMs = 3600000ULL;
        return profile;
    }

    // The Task/DAG lease gate consumes a pre-launch PERMIT, not proof that a
    // confinement mode was applied (no process exists at lease time). Derive it
    // from the owning policy engine so no fixture asserts the bool by hand: a
    // fixture writing `= true` proves only that a value was copied.
    bool LeaseConfinementPermit()
    {
        policy::OperationProfile profile;
        profile.profileId = "fixture-task-execution";
        profile.confinementMode = policy::ConfinementMode::RestrictedLowIntegrity;
        profile.networkPolicy = policy::NetworkPolicy::ApprovedWebToolsOnly;
        profile.allowedActions = {
            policy::MaterialAction::ReadWorkspace,
            policy::MaterialAction::ExecuteCommand };
        return policy::PolicyEngine::ValidateConfinementRequest(
            profile, policy::ActorKind::Agent, policy::MaterialAction::ExecuteCommand).allowed;
    }

    // -------------------------------------------------------------------------
    // (a) Real ExecutionKernel::Launch inside isolated staging + B6 publication
    // -------------------------------------------------------------------------
    void TestIsolatedKernelExecutionAndB6Publication()
    {
        ScopedTempSandbox box(L"exec_pub");
        WriteTextFile(box.canonicalRoot / L"src" / L"app.txt", "baseline-v1\n");
        WriteTextFile(box.canonicalRoot / L"README.md", "project readme\n");

        workspace::WorkspaceManager wsMgr;
        auto bindRes = wsMgr.BindProjectRoot("proj-1", box.canonicalRoot.wstring(), box.stagingBase.wstring());
        EXPECT(bindRes.valid);

        tasks::TaskDagEngine dag;
        tasks::TaskContract contract;
        contract.taskId = "task-edit-app";
        contract.workRequestId = "wr-1";
        contract.projectId = "proj-1";
        contract.approvedEpoch = 1;
        contract.graphRevision = 1;
        contract.snapshotDigest = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
        contract.assignedCli = policy::CliId::HermesAgent;
        contract.writeScope = { L"src/app.txt" };
        contract.allowedCapabilities = { "shell.build" };
        contract.blockingCriteriaIds = { "crit-1" };

        EXPECT(dag.CreateTask(contract).ok);
        EXPECT(dag.AuthorizeTask("task-edit-app", 1, 1).ok);
        EXPECT(dag.EvaluateTaskDependencies("task-edit-app").ok);

        tasks::LeaseAdmissionContext adm;
        adm.projectId = "proj-1";
        adm.currentApprovedEpoch = 1;
        adm.currentGraphRevision = 1;
        adm.currentSnapshotDigest = contract.snapshotDigest;
        adm.sessionId = "sess-hermes-1";
        adm.projectOpen = true;
        adm.startPermissionActive = true;
        adm.contextApplied = true;
        adm.barrierSatisfied = true;
        adm.confinementProven = LeaseConfinementPermit();
        adm.nowActiveMs = 1000;
        adm.leaseDurationMs = 60000;

        auto leaseRes = dag.RequestAndGrantLease("task-edit-app", adm);
        EXPECT(leaseRes.ok && leaseRes.lease.has_value());
        tasks::LeaseRecord const lease = *leaseRes.lease;

        workspace::WorkspaceRecord wsRec;
        std::string wsErr;
        EXPECT(wsMgr.CreateStagingWorkspace(
            "proj-1", "task-edit-app", lease.attemptId,
            { L"src\\app.txt" }, {}, wsRec, wsErr));
        EXPECT(!wsRec.stagingRoot.empty());
        EXPECT(wsRec.stagingRoot != wsRec.canonicalProjectRoot);

        // Policy must authorize executing inside stagingRoot, and MUST deny executing
        // or writing directly inside canonicalRoot.
        policy::PolicyStateSnapshot pState;
        pState.projectId = "proj-1";
        pState.approvedEpoch = 1;
        pState.projectClosure = policy::ProjectClosureStatus::Open;
        pState.startPermissionActive = true;
        pState.canonicalProjectRoot = wsRec.canonicalProjectRoot;
        pState.stagingRoot = wsRec.stagingRoot;
        pState.taskWriteScope = { wsRec.stagingRoot + L"\\src\\app.txt" };
        pState.operationProfile = MakeValidProfile(
            wsRec.canonicalProjectRoot, wsRec.stagingRoot, wsRec.stagingRoot + L"\\src\\app.txt");
        pState.activeLease = dag.BuildPolicyLeaseSnapshot(lease.leaseId);

        policy::ActionRequest execReq;
        execReq.action = policy::MaterialAction::ExecuteCommand;
        execReq.actor = policy::ActorKind::Agent;
        execReq.cliId = policy::CliId::HermesAgent;
        execReq.projectId = "proj-1";
        execReq.expectedEpoch = 1;
        execReq.taskId = lease.taskId;
        execReq.attemptId = lease.attemptId;
        execReq.leaseId = lease.leaseId;
        execReq.fencingVersion = lease.fencingVersion;
        execReq.workingDirectory = wsRec.stagingRoot;
        execReq.commandExecutable = CommandInterpreter();
        execReq.commandArguments = L"/d /s /c \"echo staged-v2> src\\app.txt\"";
        execReq.capabilityName = "shell.build";
        execReq.nowActiveMs = 1500;
        EXPECT(policy::PolicyEngine::Evaluate(execReq, pState).allowed);

        // Direct agent execution in canonical root MUST be denied.
        auto badCwdReq = execReq;
        badCwdReq.workingDirectory = wsRec.canonicalProjectRoot;
        auto badCwdDecision = policy::PolicyEngine::Evaluate(badCwdReq, pState);
        EXPECT(!badCwdDecision.allowed);
        EXPECT(badCwdDecision.errorCode == policy::ErrorCode::PolicyDenied);

        // Direct agent write to canonical root MUST be denied.
        policy::ActionRequest directWriteReq = execReq;
        directWriteReq.action = policy::MaterialAction::WriteWorkspace;
        directWriteReq.targetPath = wsRec.canonicalProjectRoot + L"\\src\\app.txt";
        auto directWriteDecision = policy::PolicyEngine::Evaluate(directWriteReq, pState);
        EXPECT(!directWriteDecision.allowed);
        EXPECT(directWriteDecision.errorCode == policy::ErrorCode::PolicyDenied);

        // Run real ExecutionKernel::Launch inside isolated staging workspace.
        kernel::Spec spec;
        spec.applicationPath = CommandInterpreter();
        spec.arguments = execReq.commandArguments;
        spec.workingDirectory = wsRec.stagingRoot;
        kernel::Limits limits;
        limits.wallClock = std::chrono::milliseconds(10000);
        auto proc = kernel::Launch(spec, limits);
        EXPECT(proc.valid());
        auto outcome = proc.wait();
        EXPECT(outcome.error == kernel::Error::None);
        EXPECT(outcome.exited);
        EXPECT(outcome.exitCode == 0);
        EXPECT(outcome.resumePreviousSuspendCount == 1);

        // Canonical root MUST remain completely untouched while staging has the edit.
        EXPECT(ReadTextFile(box.canonicalRoot / L"src" / L"app.txt") == "baseline-v1\n");
        std::string stagedContent = ReadTextFile(fs::path(wsRec.stagingRoot) / L"src" / L"app.txt");
        EXPECT(stagedContent.find("staged-v2") != std::string::npos);

        // Staging diff check verifies only src\app.txt changed.
        auto diff = wsMgr.InspectStagingDiff(wsRec.workspaceId);
        EXPECT(diff.valid && !diff.hasOutOfScopeChanges);
        EXPECT(diff.modifiedFiles.size() == 1);
        EXPECT(diff.modifiedFiles[0] == L"src\\app.txt");

        // Publication with validationPassed=false MUST fail closed.
        auto unvalidatedPub = wsMgr.PublishStagingToRoot(
            wsRec.workspaceId, pState, lease.leaseId, lease.fencingVersion, false, 2000, 2000);
        EXPECT(!unvalidatedPub.succeeded);
        EXPECT(unvalidatedPub.errorCode == policy::ErrorCode::PreconditionFailed);
        EXPECT(ReadTextFile(box.canonicalRoot / L"src" / L"app.txt") == "baseline-v1\n");

        // Publication with validationPassed=true succeeds via B6 journal!
        auto pubRes = wsMgr.PublishStagingToRoot(
            wsRec.workspaceId, pState, lease.leaseId, lease.fencingVersion, true, 2000, 2000);
        EXPECT(pubRes.succeeded);
        EXPECT(pubRes.entries.size() == 1);
        EXPECT(pubRes.entries[0].status == workspace::JournalEntryStatus::Verified);
        EXPECT(ReadTextFile(box.canonicalRoot / L"src" / L"app.txt") == stagedContent);

        // Out-of-scope write in staging (README.md) must fail InspectStagingDiff & Publish.
        WriteTextFile(fs::path(wsRec.stagingRoot) / L"README.md", "rogue edit\n");
        auto rogueDiff = wsMgr.InspectStagingDiff(wsRec.workspaceId);
        EXPECT(!rogueDiff.valid && rogueDiff.hasOutOfScopeChanges);
        auto roguePub = wsMgr.PublishStagingToRoot(
            wsRec.workspaceId, pState, lease.leaseId, lease.fencingVersion, true, 2100, 2100);
        EXPECT(!roguePub.succeeded);
        EXPECT(ReadTextFile(box.canonicalRoot / L"README.md") == "project readme\n");

        // Concurrent user edit conflict check (B6): restore README, create fresh task/staging,
        // edit canonical file externally, then verify Publish rejects with ConflictingUserEdit.
        WriteTextFile(fs::path(wsRec.stagingRoot) / L"README.md", "project readme\n");
        tasks::TaskContract c2 = contract;
        c2.taskId = "task-conflict";
        EXPECT(dag.CreateTask(c2).ok);
        EXPECT(dag.AuthorizeTask("task-conflict", 1, 1).ok);
        EXPECT(dag.EvaluateTaskDependencies("task-conflict").ok);
        EXPECT(dag.SubmitAttemptResult(
            "task-edit-app", lease.attemptId, lease.leaseId, lease.fencingVersion,
            1, 2200, true, true, "done").ok);

        auto lease2 = dag.RequestAndGrantLease("task-conflict", adm);
        EXPECT(lease2.ok && lease2.lease.has_value());
        workspace::WorkspaceRecord ws2;
        EXPECT(wsMgr.CreateStagingWorkspace(
            "proj-1", "task-conflict", lease2.lease->attemptId,
            { L"src\\app.txt" }, {}, ws2, wsErr));
        WriteTextFile(fs::path(ws2.stagingRoot) / L"src" / L"app.txt", "agent-version\n");
        // User concurrently modifies canonical root!
        WriteTextFile(box.canonicalRoot / L"src" / L"app.txt", "user-concurrent-edit\n");

        policy::PolicyStateSnapshot pState2 = pState;
        pState2.stagingRoot = ws2.stagingRoot;
        pState2.taskWriteScope = { ws2.stagingRoot + L"\\src\\app.txt" };
        pState2.operationProfile = MakeValidProfile(
            ws2.canonicalProjectRoot, ws2.stagingRoot, ws2.stagingRoot + L"\\src\\app.txt");
        pState2.activeLease = dag.BuildPolicyLeaseSnapshot(lease2.lease->leaseId);

        auto conflictPub = wsMgr.PublishStagingToRoot(
            ws2.workspaceId, pState2, lease2.lease->leaseId, lease2.lease->fencingVersion, true, 2500, 2500);
        EXPECT(!conflictPub.succeeded);
        EXPECT(conflictPub.errorCode == policy::ErrorCode::ConflictingUserEdit);
        EXPECT(ReadTextFile(box.canonicalRoot / L"src" / L"app.txt") == "user-concurrent-edit\n");
    }

    // -------------------------------------------------------------------------
    // (b) Real NTFS junction / reparse-point / sibling-prefix / policy denials
    // -------------------------------------------------------------------------
    void TestReparseJunctionSiblingAndPolicyDenials()
    {
        ScopedTempSandbox box(L"junction_policy");
        WriteTextFile(box.canonicalRoot / L"src" / L"main.cpp", "int main() { return 0; }\n");
        WriteTextFile(box.siblingProj2 / L"secret.txt", "sibling-secret\n");
        WriteTextFile(box.outsideDir / L"outside.txt", "outside-secret\n");

        // Create a REAL NTFS directory junction inside canonicalRoot/staging pointing to outsideDir.
        fs::path junctionPath = box.stagingBase / L"escape_junction";
        {
            kernel::Spec mklinkSpec;
            mklinkSpec.applicationPath = CommandInterpreter();
            mklinkSpec.arguments = L"/d /s /c \"mklink /J \"" + junctionPath.wstring() +
                L"\" \"" + box.outsideDir.wstring() + L"\"\"";
            auto proc = kernel::Launch(mklinkSpec, kernel::Limits{});
            EXPECT(proc.valid());
            auto out = proc.wait();
            EXPECT(out.error == kernel::Error::None && out.exited && out.exitCode == 0);
        }
        DWORD const jAttrs = GetFileAttributesW(junctionPath.c_str());
        EXPECT(jAttrs != INVALID_FILE_ATTRIBUTES);
        EXPECT((jAttrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0);

        // 1. ValidateContainedPath MUST reject junction and files reached through it!
        auto jCheck1 = workspace::WorkspaceManager::ValidateContainedPath(
            box.stagingBase.wstring(), junctionPath.wstring(), true);
        EXPECT(!jCheck1.valid);
        EXPECT(jCheck1.errorCode == policy::ErrorCode::PathIdentityUnsafe);

        auto jCheck2 = workspace::WorkspaceManager::ValidateContainedPath(
            box.stagingBase.wstring(), (junctionPath / L"outside.txt").wstring(), true);
        EXPECT(!jCheck2.valid);
        EXPECT(jCheck2.errorCode == policy::ErrorCode::PathIdentityUnsafe);

        // 2. ComputeSnapshot MUST also reject workspace containing a reparse point / junction!
        workspace::WorkspaceSnapshot snap;
        std::string snapErr;
        EXPECT(!workspace::WorkspaceManager::ComputeSnapshot(box.stagingBase.wstring(), snap, snapErr));

        // 3. Sibling-prefix escape (proj2 vs proj) MUST be rejected!
        auto siblingCheck = workspace::WorkspaceManager::ValidateContainedPath(
            box.canonicalRoot.wstring(), (box.siblingProj2 / L"secret.txt").wstring(), true);
        EXPECT(!siblingCheck.valid);
        EXPECT(siblingCheck.errorCode == policy::ErrorCode::PathIdentityUnsafe);
        EXPECT(!policy::PolicyEngine::IsPathWithinPrefix(
            (box.siblingProj2 / L"secret.txt").wstring(), box.canonicalRoot.wstring()));

        // 4. Relative '..' traversal, UNC paths, ADS, and reserved device names MUST be rejected!
        auto dotdotCheck = workspace::WorkspaceManager::ValidateContainedPath(
            box.canonicalRoot.wstring(),
            box.canonicalRoot.wstring() + L"\\..\\outside\\outside.txt",
            false);
        EXPECT(!dotdotCheck.valid);
        EXPECT(!policy::PolicyEngine::IsPathWithinPrefix(
            L"\\\\evil-server\\share\\file.txt", box.canonicalRoot.wstring()));
        EXPECT(policy::PolicyEngine::HasUnsafeLexicalPathSyntax(box.canonicalRoot.wstring() + L"\\file.txt:ads"));
        EXPECT(policy::PolicyEngine::HasUnsafeLexicalPathSyntax(box.canonicalRoot.wstring() + L"\\CON.txt"));

        // 5. PolicyEngine negative checks: unproven confinement, bypass flags, model flags,
        //    prohibited tools, stopHold, closed project, unapproved outside-root reads, network denied.
        policy::PolicyStateSnapshot state;
        state.projectId = "proj-1";
        state.approvedEpoch = 3;
        state.projectClosure = policy::ProjectClosureStatus::Open;
        state.startPermissionActive = true;
        state.canonicalProjectRoot = box.canonicalRoot.wstring();
        state.stagingRoot = box.stagingBase.wstring() + L"\\taskA";
        state.operationProfile = MakeValidProfile(
            state.canonicalProjectRoot, state.stagingRoot, state.stagingRoot);
        state.operationProfile->explicitRuntimeConfigExceptions = {
            box.outsideDir.wstring() + L"\\cli_config.json"
        };

        policy::LeasePolicySnapshot leaseSnap;
        leaseSnap.leaseId = "lease-1";
        leaseSnap.taskId = "task-1";
        leaseSnap.attemptId = "att-1";
        leaseSnap.projectId = "proj-1";
        leaseSnap.approvedEpoch = 3;
        leaseSnap.assignedCli = policy::CliId::ClaudeCode;
        leaseSnap.status = policy::LeasePolicyStatus::Active;
        leaseSnap.fencingVersion = 5;
        leaseSnap.minimumAcceptedFencingVersion = 5;
        leaseSnap.expiresAtActiveMs = 10000;
        state.activeLease = leaseSnap;

        policy::ActionRequest req;
        req.action = policy::MaterialAction::ExecuteCommand;
        req.actor = policy::ActorKind::Agent;
        req.cliId = policy::CliId::ClaudeCode;
        req.projectId = "proj-1";
        req.expectedEpoch = 3;
        req.taskId = "task-1";
        req.attemptId = "att-1";
        req.leaseId = "lease-1";
        req.fencingVersion = 5;
        req.workingDirectory = state.stagingRoot;
        req.commandExecutable = L"C:\\Tools\\claude.exe";
        req.commandArguments = L"--print hello";
        req.capabilityName = "shell.build";
        req.nowActiveMs = 1000;
        EXPECT(policy::PolicyEngine::Evaluate(req, state).allowed);

        // Bypass flag denied
        auto bypassReq = req;
        bypassReq.commandArguments = L"--dangerously-skip-permissions --print hi";
        auto bypassDec = policy::PolicyEngine::Evaluate(bypassReq, state);
        EXPECT(!bypassDec.allowed && bypassDec.errorCode == policy::ErrorCode::PolicyDenied);

        // Model override flag denied
        auto modelReq = req;
        modelReq.commandArguments = L"--model=claude-other --print hi";
        auto modelDec = policy::PolicyEngine::Evaluate(modelReq, state);
        EXPECT(!modelDec.allowed && modelDec.errorCode == policy::ErrorCode::PolicyDenied);

        // Prohibited tool denied
        auto runasReq = req;
        runasReq.commandExecutable = L"C:\\Windows\\System32\\runas.exe";
        auto runasDec = policy::PolicyEngine::Evaluate(runasReq, state);
        EXPECT(!runasDec.allowed && runasDec.errorCode == policy::ErrorCode::PolicyDenied);

        // Unproven confinement denied: removing the recorded observation is the
        // only way to become unproven, and it must refuse.
        auto unprovenState = state;
        unprovenState.operationProfile->confinementProof.reset();
        auto unprovenDec = policy::PolicyEngine::Evaluate(req, unprovenState);
        EXPECT(!unprovenDec.allowed && unprovenDec.errorCode == policy::ErrorCode::ConfinementUnproven);
        EXPECT(unprovenDec.reasonCode == "CONFINEMENT_UNPROVEN");

        // Stop hold denied
        auto stoppedState = state;
        stoppedState.stopHold = true;
        auto stopDec = policy::PolicyEngine::Evaluate(req, stoppedState);
        EXPECT(!stopDec.allowed && stopDec.errorCode == policy::ErrorCode::AuthorityRevoked);

        // Closed project denied
        auto closedState = state;
        closedState.projectClosure = policy::ProjectClosureStatus::Closed;
        auto closedDec = policy::PolicyEngine::Evaluate(req, closedState);
        EXPECT(!closedDec.allowed && closedDec.errorCode == policy::ErrorCode::IllegalState);

        // Unapproved outside read denied vs explicit CLI runtime config exception allowed
        policy::ActionRequest readReq = req;
        readReq.action = policy::MaterialAction::ReadWorkspace;
        readReq.targetPath = box.outsideDir.wstring() + L"\\outside.txt";
        EXPECT(!policy::PolicyEngine::Evaluate(readReq, state).allowed);
        readReq.targetPath = box.outsideDir.wstring() + L"\\cli_config.json";
        EXPECT(policy::PolicyEngine::Evaluate(readReq, state).allowed);

        // Network denied
        policy::ActionRequest netReq = req;
        netReq.action = policy::MaterialAction::NetworkAccess;
        netReq.networkHost = "example.com";
        EXPECT(!policy::PolicyEngine::Evaluate(netReq, state).allowed);
    }

    // -------------------------------------------------------------------------
    // (c) Stale fencingVersion, lease expiry, and revoked lease result rejection
    // -------------------------------------------------------------------------
    void TestStaleFencingAndLeaseRevocation()
    {
        tasks::TaskDagEngine dag;
        tasks::TaskContract c;
        c.taskId = "t-fence";
        c.projectId = "proj-f";
        c.approvedEpoch = 2;
        c.graphRevision = 1;
        c.snapshotDigest = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
        c.assignedCli = policy::CliId::KiloCode;
        c.writeScope = { L"src/a.cpp" };
        c.blockingCriteriaIds = { "crit-a" };
        c.maxActiveDurationMs = 10000;

        EXPECT(dag.CreateTask(c).ok);
        EXPECT(dag.AuthorizeTask("t-fence", 1, 2).ok);
        EXPECT(dag.EvaluateTaskDependencies("t-fence").ok);

        tasks::LeaseAdmissionContext ctx;
        ctx.projectId = "proj-f";
        ctx.currentApprovedEpoch = 2;
        ctx.currentGraphRevision = 1;
        ctx.currentSnapshotDigest = c.snapshotDigest;
        ctx.sessionId = "sess-kilo-1";
        ctx.projectOpen = true;
        ctx.startPermissionActive = true;
        ctx.contextApplied = true;
        ctx.barrierSatisfied = true;
        ctx.confinementProven = LeaseConfinementPermit();
        ctx.nowActiveMs = 100;
        ctx.leaseDurationMs = 5000;

        auto g1 = dag.RequestAndGrantLease("t-fence", ctx);
        EXPECT(g1.ok && g1.lease.has_value());
        auto const lease1 = *g1.lease;
        EXPECT(lease1.fencingVersion >= 1);

        // Single active owner: duplicate simultaneous lease MUST be rejected!
        auto dupGrant = dag.RequestAndGrantLease("t-fence", ctx);
        EXPECT(!dupGrant.ok);
        EXPECT(dupGrant.errorCode == policy::ErrorCode::InstanceOwnershipConflict);

        // Renew within maxActiveDurationMs works; exceeding maxActiveDurationMs fails!
        auto renOk = dag.RenewLease(lease1.leaseId, lease1.recordVersion, 2000, 5000);
        EXPECT(renOk.ok && renOk.lease->renewCount == 1);
        auto renOver = dag.RenewLease(lease1.leaseId, renOk.lease->recordVersion, 2000, 20000);
        EXPECT(!renOver.ok && renOver.errorCode == policy::ErrorCode::DeadlineExpired);

        // Revoke lease1 and confirm revocation -> fencing floor rises strictly above lease1.fencingVersion.
        auto rev = dag.RevokeLease(lease1.leaseId, "Stale worker revoked", false);
        EXPECT(rev.ok && rev.lease->state == tasks::LeaseState::Revoking);

        // Submitting result during REVOKING with old fencingVersion MUST fail closed!
        auto lateRes1 = dag.SubmitAttemptResult(
            "t-fence", lease1.attemptId, lease1.leaseId, lease1.fencingVersion,
            2, 2500, true, true, "late output");
        EXPECT(!lateRes1.ok);
        EXPECT(lateRes1.errorCode == policy::ErrorCode::AuthorityRevoked);

        // Confirm revocation -> task returns to READY for a fresh fenced attempt.
        EXPECT(dag.ConfirmLeaseRevoked(lease1.leaseId, true).ok);
        EXPECT(dag.GetTask("t-fence")->state == tasks::TaskState::Ready);

        // Grant lease2 -> monotonic fencingVersion MUST be strictly greater than lease1.fencingVersion.
        ctx.nowActiveMs = 3000;
        auto g2 = dag.RequestAndGrantLease("t-fence", ctx);
        EXPECT(g2.ok && g2.lease.has_value());
        auto const lease2 = *g2.lease;
        EXPECT(lease2.fencingVersion > lease1.fencingVersion);

        // Submitting with lease2 IDs but stale fencingVersion (lease1.fencingVersion) MUST fail closed!
        auto staleFenceRes = dag.SubmitAttemptResult(
            "t-fence", lease2.attemptId, lease2.leaseId, lease1.fencingVersion,
            2, 3500, true, true, "stale fence");
        EXPECT(!staleFenceRes.ok);
        EXPECT(staleFenceRes.errorCode == policy::ErrorCode::StaleVersion);
        EXPECT(dag.GetTask("t-fence")->state == tasks::TaskState::Running);

        // PolicyEngine also rejects stale fencingVersion against lease2 snapshot!
        policy::PolicyStateSnapshot ps;
        ps.projectId = "proj-f";
        ps.approvedEpoch = 2;
        ps.projectClosure = policy::ProjectClosureStatus::Open;
        ps.startPermissionActive = true;
        ps.canonicalProjectRoot = L"C:\\Fake\\proj";
        ps.stagingRoot = L"C:\\Fake\\staging";
        ps.operationProfile = MakeValidProfile(ps.canonicalProjectRoot, ps.stagingRoot, ps.stagingRoot, ps.projectId);
        ps.activeLease = dag.BuildPolicyLeaseSnapshot(lease2.leaseId);

        policy::ActionRequest ar;
        ar.action = policy::MaterialAction::WriteWorkspace;
        ar.actor = policy::ActorKind::Agent;
        ar.cliId = policy::CliId::KiloCode;
        ar.projectId = "proj-f";
        ar.expectedEpoch = 2;
        ar.taskId = "t-fence";
        ar.attemptId = lease2.attemptId;
        ar.leaseId = lease2.leaseId;
        ar.fencingVersion = lease1.fencingVersion; // STALE!
        ar.targetPath = ps.stagingRoot + L"\\src\\a.cpp";
        ar.nowActiveMs = 3500;
        auto pDec = policy::PolicyEngine::Evaluate(ar, ps);
        EXPECT(!pDec.allowed && pDec.errorCode == policy::ErrorCode::StaleVersion);

        // Lease expiry rejection: advance past lease2.expiresAtActiveMs -> SubmitAttemptResult fails closed!
        auto expRes = dag.SubmitAttemptResult(
            "t-fence", lease2.attemptId, lease2.leaseId, lease2.fencingVersion,
            2, lease2.expiresAtActiveMs + 1, true, true, "after expiry");
        EXPECT(!expRes.ok && expRes.errorCode == policy::ErrorCode::DeadlineExpired);

        // Begin & confirm expiry -> returns to READY; then grant lease3 and complete cleanly!
        EXPECT(dag.BeginLeaseExpiry(lease2.leaseId, lease2.expiresAtActiveMs).ok);
        EXPECT(dag.ConfirmLeaseExpired(lease2.leaseId, true).ok);
        ctx.nowActiveMs = lease2.expiresAtActiveMs + 10;
        auto g3 = dag.RequestAndGrantLease("t-fence", ctx);
        EXPECT(g3.ok && g3.lease->fencingVersion > lease2.fencingVersion);
        EXPECT(dag.SubmitAttemptResult(
            "t-fence", g3.lease->attemptId, g3.lease->leaseId, g3.lease->fencingVersion,
            2, ctx.nowActiveMs + 100, true, true, "verified").ok);
        EXPECT(dag.GetTask("t-fence")->state == tasks::TaskState::Completed);
        EXPECT(dag.GetLease(g3.lease->leaseId)->state == tasks::LeaseState::Released);
    }

    // -------------------------------------------------------------------------
    // (d) DAG cycles, dependency promotion, writeScope overlap vs disjointness
    // -------------------------------------------------------------------------
    void TestDagCyclesAndWriteScopeSerialization()
    {
        // 1. Cycle rejection.
        {
            tasks::TaskDagEngine cycleDag;
            tasks::TaskContract a, b, c;
            a.taskId = "A"; a.projectId = "p-cyc"; a.approvedEpoch = 1; a.assignedCli = policy::CliId::HermesAgent;
            a.dependencies = { "C" }; a.blockingCriteriaIds = { "c1" };
            b.taskId = "B"; b.projectId = "p-cyc"; b.approvedEpoch = 1; b.assignedCli = policy::CliId::KiloCode;
            b.dependencies = { "A" }; b.blockingCriteriaIds = { "c1" };
            c.taskId = "C"; c.projectId = "p-cyc"; c.approvedEpoch = 1; c.assignedCli = policy::CliId::ClaudeCode;
            c.dependencies = { "B" }; c.blockingCriteriaIds = { "c1" };

            EXPECT(cycleDag.CreateTask(a).ok);
            EXPECT(cycleDag.CreateTask(b).ok);
            EXPECT(cycleDag.CreateTask(c).ok);
            auto val = cycleDag.ValidateDag("p-cyc");
            EXPECT(!val.valid);
            EXPECT(!cycleDag.AuthorizeTask("A", 1, 1).ok);
        }

        // 2. Acyclic DAG + overlapping writeScope serialization vs disjoint parallel admission.
        tasks::TaskDagEngine dag;
        auto makeTask = [](std::string id, policy::CliId cli, std::vector<std::string> deps, std::vector<std::wstring> writes)
        {
            tasks::TaskContract t;
            t.taskId = std::move(id);
            t.projectId = "p-dag";
            t.approvedEpoch = 1;
            t.graphRevision = 1;
            t.snapshotDigest = "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc";
            t.assignedCli = cli;
            t.dependencies = std::move(deps);
            t.writeScope = std::move(writes);
            t.blockingCriteriaIds = { "crit" };
            return t;
        };

        auto t1 = makeTask("t1-core", policy::CliId::HermesAgent, {}, { L"src/core" });
        auto t2 = makeTask("t2-core-file", policy::CliId::KiloCode, {}, { L"src/core/parser.cpp" }); // overlaps t1!
        auto t3 = makeTask("t3-docs", policy::CliId::ClaudeCode, {}, { L"docs/guide.md" });          // disjoint!
        auto t4 = makeTask("t4-core2", policy::CliId::KiloCode, {}, { L"src/core2/util.cpp" });     // sibling prefix, disjoint!
        auto t5 = makeTask("t5-after-t1", policy::CliId::HermesAgent, { "t1-core" }, { L"src/final.txt" });

        EXPECT(dag.CreateTask(t1).ok);
        EXPECT(dag.CreateTask(t2).ok);
        EXPECT(dag.CreateTask(t3).ok);
        EXPECT(dag.CreateTask(t4).ok);
        EXPECT(dag.CreateTask(t5).ok);

        auto dagCheck = dag.ValidateDag("p-dag");
        EXPECT(dagCheck.valid);
        EXPECT(dagCheck.topologicalOrder.size() == 5);

        for (auto const* id : { "t1-core", "t2-core-file", "t3-docs", "t4-core2", "t5-after-t1" })
        {
            EXPECT(dag.AuthorizeTask(id, 1, 1).ok);
            EXPECT(dag.EvaluateTaskDependencies(id).ok);
        }

        // t5 depends on t1 -> WAITING_DEPENDENCY; t1..t4 -> READY.
        EXPECT(dag.GetTask("t5-after-t1")->state == tasks::TaskState::WaitingDependency);
        EXPECT(dag.GetTask("t1-core")->state == tasks::TaskState::Ready);

        // Parallel selection must NOT include both t1 and t2!
        auto parallel = dag.SelectParallelEligibleTasks("p-dag");
        EXPECT(parallel.size() == 3); // t1-core, t3-docs, t4-core2
        EXPECT(tasks::TaskDagEngine::WriteScopesConflict(t1, t2));
        EXPECT(!tasks::TaskDagEngine::WriteScopesConflict(t1, t3));
        EXPECT(!tasks::TaskDagEngine::WriteScopesConflict(t1, t4));

        tasks::LeaseAdmissionContext ctx;
        ctx.projectId = "p-dag";
        ctx.currentApprovedEpoch = 1;
        ctx.currentGraphRevision = 1;
        ctx.currentSnapshotDigest = t1.snapshotDigest;
        ctx.sessionId = "sess-1";
        ctx.projectOpen = true;
        ctx.startPermissionActive = true;
        ctx.contextApplied = true;
        ctx.barrierSatisfied = true;
        ctx.confinementProven = LeaseConfinementPermit();
        ctx.nowActiveMs = 100;

        // Grant t1 -> RUNNING.
        auto l1 = dag.RequestAndGrantLease("t1-core", ctx);
        EXPECT(l1.ok);

        // Attempting t2 while t1 is RUNNING MUST be rejected (overlapping writeScope)!
        auto l2Blocked = dag.RequestAndGrantLease("t2-core-file", ctx);
        EXPECT(!l2Blocked.ok && l2Blocked.errorCode == policy::ErrorCode::IllegalState);

        // Disjoint tasks t3 and t4 MUST be admitted in parallel!
        auto l3 = dag.RequestAndGrantLease("t3-docs", ctx);
        auto l4 = dag.RequestAndGrantLease("t4-core2", ctx);
        EXPECT(l3.ok && l4.ok);

        // Complete t1 -> automatically promotes t5-after-t1 to READY AND unblocks t2!
        EXPECT(dag.SubmitAttemptResult(
            "t1-core", l1.lease->attemptId, l1.lease->leaseId, l1.lease->fencingVersion,
            1, 500, true, true, "t1 done").ok);
        EXPECT(dag.GetTask("t5-after-t1")->state == tasks::TaskState::Ready);

        auto l2Now = dag.RequestAndGrantLease("t2-core-file", ctx);
        EXPECT(l2Now.ok);
        auto l5Now = dag.RequestAndGrantLease("t5-after-t1", ctx);
        EXPECT(l5Now.ok);
    }

    // -------------------------------------------------------------------------
    // (e) Handoff #9: fencing, cessation check, barrier, recovery, timeout hold
    // -------------------------------------------------------------------------
    void TestHandoffMachineNine()
    {
        tasks::TaskDagEngine dag;
        handoff::HandoffManager handoffMgr;

        tasks::TaskContract t;
        t.taskId = "t-handoff";
        t.projectId = "proj-h";
        t.approvedEpoch = 4;
        t.graphRevision = 2;
        t.snapshotDigest = "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd";
        t.assignedCli = policy::CliId::ClaudeCode;
        t.writeScope = { L"src/module.cpp" };
        t.blockingCriteriaIds = { "crit-h" };
        EXPECT(dag.CreateTask(t).ok);
        EXPECT(dag.AuthorizeTask("t-handoff", 1, 4).ok);
        EXPECT(dag.EvaluateTaskDependencies("t-handoff").ok);

        tasks::LeaseAdmissionContext adm;
        adm.projectId = "proj-h";
        adm.currentApprovedEpoch = 4;
        adm.currentGraphRevision = 2;
        adm.currentSnapshotDigest = t.snapshotDigest;
        adm.sessionId = "claude-sess-old";
        adm.projectOpen = true;
        adm.startPermissionActive = true;
        adm.contextApplied = true;
        adm.barrierSatisfied = true;
        adm.confinementProven = LeaseConfinementPermit();
        adm.nowActiveMs = 1000;

        auto oldLeaseRes = dag.RequestAndGrantLease("t-handoff", adm);
        EXPECT(oldLeaseRes.ok);
        auto const oldLease = *oldLeaseRes.lease;

        // Closed project cannot begin handoff (H13).
        handoff::BeginHandoffCommand closedCmd;
        closedCmd.idempotencyKey = "idem-handoff-closed";
        closedCmd.projectId = "proj-h";
        closedCmd.cliId = policy::CliId::ClaudeCode;
        closedCmd.sourceSessionId = "claude-sess-old";
        closedCmd.approvedEpoch = 4;
        closedCmd.graphRevision = 2;
        closedCmd.snapshotDigest = t.snapshotDigest;
        closedCmd.projectOpen = false;
        closedCmd.projectClosed = true;
        closedCmd.startPermissionActive = true;
        closedCmd.nowActiveMs = 1100;
        EXPECT(handoffMgr.BeginSessionHandoff(closedCmd, dag).resultKind == handoff::ResultKind::Refused);

        // BeginSessionHandoff -> FENCING_SOURCE, holdActive=true, old lease fenced!
        handoff::BeginHandoffCommand beginCmd = closedCmd;
        beginCmd.idempotencyKey = "idem-handoff-0001";
        beginCmd.projectOpen = true;
        beginCmd.projectClosed = false;
        beginCmd.affectedOperationIds = { "t-handoff" };
        auto b1 = handoffMgr.BeginSessionHandoff(beginCmd, dag);
        EXPECT(b1.resultKind == handoff::ResultKind::Committed && b1.record.has_value());
        EXPECT(b1.record->state == handoff::HandoffState::FencingSource);
        EXPECT(b1.record->holdActive);
        EXPECT(dag.HasSchedulingHold("proj-h", policy::CliId::ClaudeCode));

        // Verify old lease was immediately fenced and late result is rejected (H14)!
        EXPECT(dag.GetLease(oldLease.leaseId)->fenced);
        EXPECT(dag.GetLease(oldLease.leaseId)->state == tasks::LeaseState::Revoking);
        auto lateSubmit = dag.SubmitAttemptResult(
            "t-handoff", oldLease.attemptId, oldLease.leaseId, oldLease.fencingVersion,
            4, 1200, true, true, "late after handoff fence");
        EXPECT(!lateSubmit.ok && lateSubmit.errorCode == policy::ErrorCode::AuthorityRevoked);

        // H01: Duplicate Begin with identical key returns Duplicate and same handoff.
        auto bDup = handoffMgr.BeginSessionHandoff(beginCmd, dag);
        EXPECT(bDup.resultKind == handoff::ResultKind::Duplicate);
        EXPECT(bDup.record->handoffId == b1.record->handoffId);

        // H02: Competing different replacement for same (project, CLI) is refused.
        handoff::BeginHandoffCommand competingCmd = beginCmd;
        competingCmd.idempotencyKey = "idem-handoff-competing";
        auto bComp = handoffMgr.BeginSessionHandoff(competingCmd, dag);
        EXPECT(bComp.resultKind == handoff::ResultKind::Refused);
        EXPECT(bComp.errorCode == policy::ErrorCode::InstanceOwnershipConflict);

        // H03/H04/H05: Unresolved UNKNOWN or unverified cessation MUST refuse ConfirmSourceFenced!
        handoff::SourceFenceProof incompleteFence;
        incompleteFence.allAffectedLeasesFenced = true;
        incompleteFence.gatewaySourceRetired = true;
        incompleteFence.attributableEffectsCeasedOrRevoked = true;
        incompleteFence.hasUnresolvedUnknownOutcome = true; // UNKNOWN!
        auto fFail = handoffMgr.ConfirmSourceFenced(
            b1.record->handoffId, b1.record->recordVersion, incompleteFence, dag, 1300);
        EXPECT(fFail.resultKind == handoff::ResultKind::Refused);
        EXPECT(handoffMgr.GetHandoff(b1.record->handoffId)->holdActive);

        // Real kernel process cessation check: spawn a sleeping child, verify activeProcessCount > 0,
        // cancel it, verify cessation (activeProcessCount == 0), then ConfirmSourceFenced!
        kernel::Spec sleepSpec;
        sleepSpec.applicationPath = CommandInterpreter();
        sleepSpec.arguments = L"/d /s /c \"ping -n 6 127.0.0.1 >nul\"";
        auto oldProc = kernel::Launch(sleepSpec, kernel::Limits{});
        EXPECT(oldProc.valid());
        EXPECT(oldProc.activeProcessCount() >= 1);
        oldProc.cancel();
        auto procOutcome = oldProc.wait();
        EXPECT(procOutcome.cancelled && procOutcome.terminated);
        EXPECT(oldProc.activeProcessCount() == 0);
        EXPECT(dag.ConfirmLeaseRevoked(oldLease.leaseId, true).ok);

        handoff::SourceFenceProof validFence;
        validFence.allAffectedLeasesFenced = true;
        validFence.gatewaySourceRetired = true;
        validFence.attributableEffectsCeasedOrRevoked = (oldProc.activeProcessCount() == 0);
        validFence.hasUnresolvedUnknownOutcome = false;
        auto fOk = handoffMgr.ConfirmSourceFenced(
            b1.record->handoffId, b1.record->recordVersion, validFence, dag, 1500);
        EXPECT(fOk.resultKind == handoff::ResultKind::Committed);
        EXPECT(fOk.record->state == handoff::HandoffState::AwaitingSuccessor);

        // AttachSuccessor: renaming sourceSessionId MUST be refused!
        handoff::SuccessorAttachmentProof badSucc;
        badSucc.successorSessionId = "claude-sess-old"; // same as source!
        badSucc.projectId = "proj-h";
        badSucc.cliId = policy::CliId::ClaudeCode;
        badSucc.nativeProbePassed = true;
        badSucc.sessionHealthy = true;
        badSucc.sourceFenceVerified = true;
        badSucc.projectOpen = true;
        badSucc.startPermissionActive = true;
        EXPECT(handoffMgr.AttachSuccessor(
            fOk.record->handoffId, fOk.record->recordVersion, badSucc, 1600).resultKind == handoff::ResultKind::Refused);

        // Attach distinct probed successor -> SYNCHRONIZING.
        handoff::SuccessorAttachmentProof goodSucc = badSucc;
        goodSucc.successorSessionId = "claude-sess-new-2";
        auto aOk = handoffMgr.AttachSuccessor(
            fOk.record->handoffId, fOk.record->recordVersion, goodSucc, 1700);
        EXPECT(aOk.resultKind == handoff::ResultKind::Committed);
        EXPECT(aOk.record->state == handoff::HandoffState::Synchronizing);

        // H06: ACK-only or wrong context/barrier MUST refuse ConfirmSuccessorApplied!
        handoff::SuccessorContextProof ackOnly;
        ackOnly.successorSessionId = "claude-sess-new-2";
        ackOnly.appliedEpoch = 4;
        ackOnly.appliedGraphRevision = 2;
        ackOnly.appliedSnapshotDigest = t.snapshotDigest;
        ackOnly.planApplied = true;
        ackOnly.affectedAllThreeBarrierSatisfied = true;
        ackOnly.evidenceIsApplicationNotAckOnly = false; // ACK-only!
        EXPECT(handoffMgr.ConfirmSuccessorApplied(
            aOk.record->handoffId, aOk.record->recordVersion, ackOnly, 1800).resultKind == handoff::ResultKind::Refused);

        handoff::SuccessorContextProof appliedProof = ackOnly;
        appliedProof.evidenceIsApplicationNotAckOnly = true;
        auto sOk = handoffMgr.ConfirmSuccessorApplied(
            aOk.record->handoffId, aOk.record->recordVersion, appliedProof, 1900);
        EXPECT(sOk.resultKind == handoff::ResultKind::Committed);
        EXPECT(sOk.record->state == handoff::HandoffState::ReadyToRelease);

        // H07: Successor becomes unhealthy right before completion -> BLOCKED, hold preserved!
        handoff::HandoffCompletionRecheck unhealthyRecheck;
        unhealthyRecheck.sourceStillFencedAndRetired = true;
        unhealthyRecheck.hasUnresolvedUnknownEffects = false;
        unhealthyRecheck.successorStillHealthy = false; // DIED!
        unhealthyRecheck.projectOpen = true;
        unhealthyRecheck.startPermissionActive = true;
        unhealthyRecheck.currentEpoch = 4;
        unhealthyRecheck.currentGraphRevision = 2;
        unhealthyRecheck.currentSnapshotDigest = t.snapshotDigest;
        unhealthyRecheck.barrierStillSatisfied = true;
        auto cFail = handoffMgr.CompleteSessionHandoff(
            sOk.record->handoffId, sOk.record->recordVersion, unhealthyRecheck, dag, 2000);
        EXPECT(cFail.resultKind == handoff::ResultKind::Refused);
        EXPECT(cFail.record->state == handoff::HandoffState::Blocked);
        EXPECT(cFail.record->holdActive);
        EXPECT(dag.HasSchedulingHold("proj-h", policy::CliId::ClaudeCode));

        // ResumeSessionHandoff returns to AWAITING_SUCCESSOR (never skips to COMPLETED!),
        // rejects reusing failed claude-sess-new-2, accepts claude-sess-new-3!
        handoff::ResumeHandoffCommand resumeCmd;
        resumeCmd.projectOpen = true;
        resumeCmd.startPermissionActive = true;
        resumeCmd.sourceFenceStillValid = true;
        resumeCmd.priorSuccessorFailed = true;
        resumeCmd.priorSuccessorRetiredAndFenced = true;
        resumeCmd.newDeadlineActiveMs = 100000;
        auto rOk = handoffMgr.ResumeSessionHandoff(
            cFail.record->handoffId, cFail.record->recordVersion, resumeCmd, 2100);
        EXPECT(rOk.resultKind == handoff::ResultKind::Committed);
        EXPECT(rOk.record->state == handoff::HandoffState::AwaitingSuccessor);
        EXPECT(rOk.record->holdActive);

        // Reusing rejected successor claude-sess-new-2 must be refused.
        EXPECT(handoffMgr.AttachSuccessor(
            rOk.record->handoffId, rOk.record->recordVersion, goodSucc, 2200).resultKind == handoff::ResultKind::Refused);

        goodSucc.successorSessionId = "claude-sess-new-3";
        auto a2 = handoffMgr.AttachSuccessor(rOk.record->handoffId, rOk.record->recordVersion, goodSucc, 2300);
        EXPECT(a2.resultKind == handoff::ResultKind::Committed);

        appliedProof.successorSessionId = "claude-sess-new-3";
        auto s2 = handoffMgr.ConfirmSuccessorApplied(a2.record->handoffId, a2.record->recordVersion, appliedProof, 2400);
        EXPECT(s2.resultKind == handoff::ResultKind::Committed);

        unhealthyRecheck.successorStillHealthy = true;
        auto cOk = handoffMgr.CompleteSessionHandoff(
            s2.record->handoffId, s2.record->recordVersion, unhealthyRecheck, dag, 2500);
        EXPECT(cOk.resultKind == handoff::ResultKind::Committed);
        EXPECT(cOk.record->state == handoff::HandoffState::Completed);
        EXPECT(!cOk.record->holdActive);
        EXPECT(!dag.HasSchedulingHold("proj-h", policy::CliId::ClaudeCode));

        // Now TaskDagEngine can issue a brand-new fenced lease (never transferred!) to claude-sess-new-3.
        adm.sessionId = "claude-sess-new-3";
        adm.nowActiveMs = 2600;
        auto newLeaseRes = dag.RequestAndGrantLease("t-handoff", adm);
        EXPECT(newLeaseRes.ok && newLeaseRes.lease.has_value());
        EXPECT(newLeaseRes.lease->fencingVersion > oldLease.fencingVersion);
        EXPECT(newLeaseRes.lease->leaseId != oldLease.leaseId);

        // Timeout hold test: start a handoff on KiloCode, let deadline expire -> BLOCKED + hold retained!
        handoff::BeginHandoffCommand timeoutCmd;
        timeoutCmd.idempotencyKey = "idem-timeout-0001";
        timeoutCmd.projectId = "proj-h";
        timeoutCmd.cliId = policy::CliId::KiloCode;
        timeoutCmd.sourceSessionId = "kilo-sess-1";
        timeoutCmd.approvedEpoch = 4;
        timeoutCmd.graphRevision = 2;
        timeoutCmd.snapshotDigest = t.snapshotDigest;
        timeoutCmd.projectOpen = true;
        timeoutCmd.startPermissionActive = true;
        timeoutCmd.nowActiveMs = 3000;
        timeoutCmd.timeoutMs = 500;
        auto bt = handoffMgr.BeginSessionHandoff(timeoutCmd, dag);
        EXPECT(bt.resultKind == handoff::ResultKind::Committed);

        auto expiredRes = handoffMgr.EnforceDeadline(bt.record->handoffId, 4000);
        EXPECT(expiredRes.resultKind == handoff::ResultKind::Refused);
        EXPECT(expiredRes.errorCode == policy::ErrorCode::DeadlineExpired);
        EXPECT(expiredRes.record->state == handoff::HandoffState::Blocked);
        EXPECT(expiredRes.record->holdActive);
        EXPECT(dag.HasSchedulingHold("proj-h", policy::CliId::KiloCode));
    }

    // -------------------------------------------------------------------------
    // (f) Lease admission derives context/barrier/confinement, never assumes
    // -------------------------------------------------------------------------
    void TestLeaseAdmissionRefusesUnprovenInputs()
    {
        // Decisions come from the owning engine over a registered profile, not
        // from a hand-written `allowed = true` that only proves a bool is copied.
        policy::OperationProfile requestProfile;
        requestProfile.profileId = "fixture-task-execution";
        requestProfile.confinementMode = policy::ConfinementMode::RestrictedLowIntegrity;
        requestProfile.networkPolicy = policy::NetworkPolicy::ApprovedWebToolsOnly;
        requestProfile.allowedActions = {
            policy::MaterialAction::ReadWorkspace,
            policy::MaterialAction::ExecuteCommand };
        auto const confinementAllowed = policy::PolicyEngine::ValidateConfinementRequest(
            requestProfile, policy::ActorKind::Agent, policy::MaterialAction::ExecuteCommand);
        EXPECT(confinementAllowed.allowed);

        // Same profile with an unregistered mode: the engine denies, and the
        // derivation must preserve that refusal rather than assume a default.
        policy::OperationProfile unprovenProfile = requestProfile;
        unprovenProfile.confinementMode = policy::ConfinementMode::Unproven;
        auto const confinementDenied = policy::PolicyEngine::ValidateConfinementRequest(
            unprovenProfile, policy::ActorKind::Agent, policy::MaterialAction::ExecuteCommand);
        EXPECT(!confinementDenied.allowed);

        // A request decision is a permit, never proof: without a recorded
        // observation the proof-requiring validation refuses even the
        // registered profile. This is the property the lease path relies on.
        auto const noRecordedProof = policy::PolicyEngine::ValidateConfinementPolicy(
            requestProfile, policy::ActorKind::Agent, policy::MaterialAction::ExecuteCommand, "proj-1");
        EXPECT(!noRecordedProof.allowed &&
            noRecordedProof.errorCode == policy::ErrorCode::ConfinementUnproven);

        // Every fact established by an owning record -> admissible.
        auto const ok = orchestrator::DeriveTaskLeaseAdmission(true, true, "", confinementAllowed);
        EXPECT(ok.admissible && ok.contextApplied && ok.barrierSatisfied && ok.confinementRequestPermitted);

        // A PARTIAL or malformed context snapshot: the owning service does not
        // report readiness, so nothing is assumed and its reason is preserved.
        auto const partial = orchestrator::DeriveTaskLeaseAdmission(
            false, false, "BARRIER_NOT_SATISFIED: owning context barrier is PARTIAL.", confinementAllowed);
        EXPECT(!partial.admissible);
        EXPECT(!partial.contextApplied);
        EXPECT(!partial.barrierSatisfied);
        EXPECT(!partial.confinementRequestPermitted);
        EXPECT(partial.refusalEn.find("PARTIAL") != std::string::npos);

        // Readiness reported, but the barrier projection is not satisfied.
        auto const barrierNotSatisfied =
            orchestrator::DeriveTaskLeaseAdmission(true, false, "", confinementAllowed);
        EXPECT(!barrierNotSatisfied.admissible);
        EXPECT(!barrierNotSatisfied.barrierSatisfied);

        // Barrier satisfied but the requested confinement is refused -> refuse, naming it.
        auto const noConfinement = orchestrator::DeriveTaskLeaseAdmission(true, true, "", confinementDenied);
        EXPECT(!noConfinement.admissible);
        EXPECT(!noConfinement.confinementRequestPermitted);
        EXPECT(noConfinement.refusalEn.find("confinement") != std::string::npos);

        // A default-constructed fact set establishes nothing.
        orchestrator::TaskLeaseAdmissionFacts const empty{};
        EXPECT(!empty.admissible && !empty.contextApplied && !empty.barrierSatisfied &&
            !empty.confinementRequestPermitted);
    }

    // -------------------------------------------------------------------------
    // (g) Host canonicalization for allow/deny matching and zero-default clocks
    // -------------------------------------------------------------------------
    void TestHostCanonicalizationAndDeadlineGates()
    {
        // --- Host matching: a deny list must see every spelling of the host.
        policy::PolicyStateSnapshot state;
        state.projectId = "proj-1";
        state.approvedEpoch = 1;
        state.projectClosure = policy::ProjectClosureStatus::Open;
        state.startPermissionActive = true;
        state.canonicalProjectRoot = L"C:\\Fake\\proj";
        state.stagingRoot = L"C:\\Fake\\staging";
        state.operationProfile = MakeValidProfile(
            state.canonicalProjectRoot, state.stagingRoot, state.stagingRoot);
        state.operationProfile->allowedActions.push_back(policy::MaterialAction::NetworkAccess);
        state.operationProfile->networkPolicy = policy::NetworkPolicy::ExplicitAllowlist;
        state.operationProfile->allowedNetworkHosts = { "api.example.com", ".trusted.org" };
        state.operationProfile->prohibitedNetworkHosts = { "evil.com" };

        policy::ActionRequest netReq;
        netReq.action = policy::MaterialAction::NetworkAccess;
        netReq.actor = policy::ActorKind::Controller;
        netReq.projectId = "proj-1";
        netReq.expectedEpoch = 1;
        netReq.requireLease = false;

        auto evaluateHost = [&](std::string const& host)
        {
            netReq.networkHost = host;
            return policy::PolicyEngine::Evaluate(netReq, state);
        };

        // The prohibited host is still prohibited with a port, a root dot, a
        // scheme, or as a subdomain. A non-match here would be an allow.
        EXPECT(!evaluateHost("evil.com:443").allowed);
        EXPECT(evaluateHost("evil.com:443").reasonCode == "NETWORK_HOST_PROHIBITED");
        EXPECT(!evaluateHost("evil.com.").allowed);
        EXPECT(!evaluateHost("https://evil.com:443").allowed);
        EXPECT(!evaluateHost("sub.evil.com").allowed);

        // Legitimate allowlisted hosts still pass, with the same normalization
        // and the same exact/subdomain semantics.
        EXPECT(evaluateHost("api.example.com").allowed);
        EXPECT(evaluateHost("api.example.com:8443").allowed);
        EXPECT(evaluateHost("api.example.com.").allowed);
        EXPECT(evaluateHost("sub.api.example.com").allowed);
        EXPECT(evaluateHost("x.trusted.org").allowed);
        EXPECT(!evaluateHost("trusted.org").allowed); // leading-dot pattern is a strict suffix
        EXPECT(!evaluateHost("notapi.example.com").allowed);

        // --- Confinement allow reason names only what this decision established.
        auto const confAllow = policy::PolicyEngine::ValidateConfinementPolicy(
            *state.operationProfile, policy::ActorKind::Controller,
            policy::MaterialAction::NetworkAccess, state.projectId);
        EXPECT(confAllow.allowed);
        EXPECT(confAllow.reasonCode == "CONFINEMENT_OBSERVED");
        EXPECT(confAllow.messageEn.find("epoch") == std::string::npos);
        EXPECT(confAllow.messageEn.find("lease") == std::string::npos);
        EXPECT(confAllow.messageEn.find("fence") == std::string::npos);

        // --- Wall reauthorization: a declared deadline with an unspecified
        //     clock is refused rather than treated as "before the deadline".
        policy::ActionRequest readReq;
        readReq.action = policy::MaterialAction::ReadWorkspace;
        readReq.actor = policy::ActorKind::Controller;
        readReq.projectId = "proj-1";
        readReq.expectedEpoch = 1;
        readReq.requireLease = false;
        readReq.targetPath = state.stagingRoot + L"\\src\\a.cpp";

        auto withWall = [&](bool declared, std::uint64_t now, std::uint64_t deadline)
        {
            auto r = readReq;
            r.hasWallReauthorizationDeadline = declared;
            r.nowUtcMs = now;
            r.wallReauthorizationDeadlineUtcMs = deadline;
            return policy::PolicyEngine::Evaluate(r, state);
        };
        EXPECT(withWall(false, 0, 0).allowed);
        EXPECT(!withWall(true, 0, 1000).allowed);
        EXPECT(!withWall(true, 500, 0).allowed);
        EXPECT(!withWall(true, 2000, 1000).allowed);
        EXPECT(withWall(true, 2000, 1000).reasonCode == "WALL_REAUTHORIZATION_EXPIRED");
        EXPECT(withWall(true, 500, 1000).allowed);

        // --- Lease active-time deadline: zero is not an implicit no-expiry fact.
        policy::PolicyStateSnapshot leaseState = state;
        policy::LeasePolicySnapshot lease;
        lease.leaseId = "lease-1";
        lease.taskId = "task-1";
        lease.attemptId = "att-1";
        lease.projectId = "proj-1";
        lease.approvedEpoch = 1;
        lease.assignedCli = policy::CliId::HermesAgent;
        lease.status = policy::LeasePolicyStatus::Active;
        lease.fencingVersion = 5;
        lease.minimumAcceptedFencingVersion = 5;
        leaseState.activeLease = lease;

        policy::ActionRequest writeReq;
        writeReq.action = policy::MaterialAction::WriteWorkspace;
        writeReq.actor = policy::ActorKind::Agent;
        writeReq.cliId = policy::CliId::HermesAgent;
        writeReq.projectId = "proj-1";
        writeReq.expectedEpoch = 1;
        writeReq.taskId = "task-1";
        writeReq.attemptId = "att-1";
        writeReq.leaseId = "lease-1";
        writeReq.fencingVersion = 5;
        writeReq.targetPath = state.stagingRoot + L"\\src\\a.cpp";
        writeReq.nowActiveMs = 1000;

        auto const noDeadline = policy::PolicyEngine::Evaluate(writeReq, leaseState);
        EXPECT(!noDeadline.allowed);
        EXPECT(noDeadline.reasonCode == "LEASE_DEADLINE_UNSPECIFIED");

        leaseState.activeLease->noActiveExpiry = true;
        EXPECT(policy::PolicyEngine::Evaluate(writeReq, leaseState).allowed);

        // A real deadline still governs even when no-expiry was claimed.
        leaseState.activeLease->expiresAtActiveMs = 5000;
        EXPECT(policy::PolicyEngine::Evaluate(writeReq, leaseState).allowed);
        writeReq.nowActiveMs = 6000;
        auto const expired = policy::PolicyEngine::Evaluate(writeReq, leaseState);
        EXPECT(!expired.allowed);
        EXPECT(expired.reasonCode == "LEASE_DEADLINE_EXPIRED");
    }
}

int main()
{
    std::cout << "Mayasaba Milestone 4 Verification Suite\n";
    RunTest("M4-A", "Isolated staging ExecutionKernel::Launch, untouched canonical root & B6 publish", TestIsolatedKernelExecutionAndB6Publication);
    RunTest("M4-B", "Windows NTFS directory junction, sibling-prefix, traversal & PolicyEngine denials", TestReparseJunctionSiblingAndPolicyDenials);
    RunTest("M4-C", "Stale fencingVersion, lease expiry, and revoked lease result rejection", TestStaleFencingAndLeaseRevocation);
    RunTest("M4-D", "DAG cycle rejection, dependency promotion & writeScope concurrency serialization", TestDagCyclesAndWriteScopeSerialization);
    RunTest("M4-E", "Handoff #9 lease fencing, kernel cessation, barrier proof & timeout hold", TestHandoffMachineNine);
    RunTest("M4-F", "Lease admission derives context/barrier/confinement and refuses unproven inputs", TestLeaseAdmissionRefusesUnprovenInputs);
    RunTest("M4-G", "Host canonicalization for allow/deny matching and zero-default clock gates", TestHostCanonicalizationAndDeadlineGates);

    std::cout << "Summary: " << gPassed << " passed, " << gFailures.size() << " failed.\n";
    for (auto const& f : gFailures)
    {
        std::cout << "  FAILURE: " << f << "\n";
    }
    return gFailures.empty() ? 0 : 1;
}
