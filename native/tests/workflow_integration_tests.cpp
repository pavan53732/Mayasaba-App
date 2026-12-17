// Headless integration tests.
//
// W-1/W-2: WorkflowCoordinator end-to-end delivery and mid-work interruption.
// P-*: contribution/command-receipt delivery, post-commit receipt loss,
//      response/draft/review/reply persistence, Stop, restart, project
//      switching, Handoff #9 session replacement and control-only turns.
// S-*: a SEEDED unresolved state, reconciled on restart. Distinct from the
//      P-* groups, which reach their state through the production path.
// U-*: an UNKNOWN physical outcome, its quarantine and authorized recovery.
// D-*: a Storage contract round trip through the ordinary read path (the
//      control-only flag), expected to PASS. It is not a known-defect check.
//
// Every group states its run mode: "controlled CLI" means mock_cli.exe, which
// emulates the three native protocols deterministically. NO real CLI runs here.
#include "WorkflowCoordinator.h"
#include "DeliveryContract.h"
#include "HandoffManager.h"
#include "NativeIds.h"
#include "RepositoryManifest.h"
#include "RuntimeSchemaValidator.h"
#include "Sha256Hex.h"
#include "TaskDagEngine.h"
#include "TaskDependencyProjection.h"
#include "TurnOrchestrator.h"

#include <windows.h>
#include <aclapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace mayasaba;
using namespace mayasaba::orchestrator;

namespace
{
    std::string WideToUtf8(std::wstring_view value)
    {
        if (value.empty()) return {};
        int const needed = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
            nullptr, 0, nullptr, nullptr);
        if (needed <= 0) return {};
        std::string out(static_cast<std::size_t>(needed), '\0');
        WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
            out.data(), needed, nullptr, nullptr);
        return out;
    }

    fs::path GetExecutableDir()
    {
        wchar_t buf[MAX_PATH]{};
        DWORD const len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
        return fs::path(std::wstring_view(buf, len)).parent_path();
    }

    struct TempEnv
    {
        fs::path root;
        fs::path dbPath;
        fs::path projectDir;
        fs::path mockCliExe;

        TempEnv(std::string const& tag)
        {
            wchar_t tmp[MAX_PATH]{};
            GetTempPathW(MAX_PATH, tmp);
            root = fs::path(tmp) / ("mayasaba_wf_test_" + tag + "_" + NewUuid().substr(0, 8));
            dbPath = root / "store" / "test.db";
            projectDir = root / "project";
            fs::create_directories(dbPath.parent_path());
            fs::create_directories(projectDir);
            mockCliExe = GetExecutableDir() / "mock_cli.exe";
            assert(fs::exists(mockCliExe) && "mock_cli.exe must be built alongside workflow_integration_tests.exe");
        }

        ~TempEnv()
        {
            std::error_code ec;
            fs::remove_all(root, ec);
        }
    };

    std::array<std::optional<gateway::Detection>, gateway::kCliCount> PinAndDetectMockClis(
        Storage& storage,
        fs::path const& mockCliExe)
    {
        auto const shaOpt = Sha256HexFile(mockCliExe);
        assert(shaOpt && "Failed to hash mock_cli.exe");
        std::string const exeUtf8 = WideToUtf8(mockCliExe.wstring());

        std::array<std::optional<gateway::Detection>, gateway::kCliCount> detections;
        for (int i = 0; i < gateway::kCliCount; ++i)
        {
            auto const cli = static_cast<gateway::Cli>(i);
            CliPinRecord pin;
            pin.cliKey = gateway::CliKey(cli);
            pin.canonicalPath = exeUtf8;
            pin.sha256 = *shaOpt;
            pin.updatedAt = decisions::UtcTimestampNow();
            storage.SaveCliPin(pin);

            gateway::Detection det;
            det.cli = cli;
            det.readiness = gateway::Readiness::Ready;
            gateway::ExecutableIdentity ident;
            ident.cli = cli;
            ident.canonicalPath = mockCliExe.wstring();
            ident.sha256 = *shaOpt;
            det.pinned = ident;
            det.reason = L"Pinned mock_cli.exe for deterministic workflow test.";
            detections[static_cast<std::size_t>(i)] = det;
        }
        return detections;
    }

    ProjectRecord CreateAndBindProject(Storage& storage, fs::path const& projectDir, std::string const& name)
    {
        SelectionCommit commit;
        commit.operationId = NewUuid();
        commit.proposedId = NewUuid();
        commit.name = name;
        commit.path = WideToUtf8(projectDir.wstring());
        commit.filesystemIdentity = "fid-" + NewUuid();
        commit.requestBytes = commit.operationId;
        auto const receipt = storage.CommitSelection(commit);
        assert(!receipt.project.id.empty());
        return receipt.project;
    }

    Contribution SaveUserContribution(Storage& storage, std::string const& projectId, std::string const& body)
    {
        std::string const staged = storage.StageSubmission(projectId, NewUuid(), body);
        SaveContributionDetail detail;
        auto const disp = storage.SaveContribution(projectId, staged, body, {}, detail);
        if (disp != SaveDisposition::Saved)
        {
            throw std::runtime_error("SaveContribution failed: " + detail.reasonEn);
        }
        ContributionsQuery q;
        q.projectId = projectId;
        q.limit = 50;
        auto const page = storage.ContributionsPaged(q);
        for (auto const& item : page.items)
        {
            if (item.submissionId == staged) return item;
        }
        throw std::runtime_error("Saved contribution not found in ContributionsPaged");
    }

    Contribution FindContribution(Storage& storage, std::string const& projectId,
                                  std::string const& submissionId)
    {
        ContributionsQuery query;
        query.projectId = projectId;
        query.limit = 50;
        for (auto const& item : storage.ContributionsPaged(query).items)
            if (item.submissionId == submissionId) return item;
        throw std::runtime_error("contribution not found: " + submissionId);
    }

    // ----------------------------------------------------------------------
    // CB-17 additions: contribution/receipt delivery, response/draft/review/
    // reply persistence, process interruption, restart, project switching,
    // Stop, session replacement and unresolved outcomes.
    //
    // Run mode is stated per group:
    //   * "controlled CLI" - mock_cli.exe, pinned as all three CLIs. It emulates
    //     the three native protocols deterministically and performs no provider
    //     inference. This file runs NO real CLI.
    //   * "no CLI" - the group exercises Storage, orchestrator bookkeeping or
    //     Handoff #9 without launching a process.
    //
    // A [S-...] group SEEDS a state through owner APIs to reproduce what a live
    // run could leave behind. Its assertions are evidence about reconciliation
    // of that state, never evidence that a live run produces or recovers it.
    // ----------------------------------------------------------------------

    // assert() is compiled out of the Release build this project uses, so a
    // new check that must actually run is a Require, not an assert.
    void Require(bool condition, std::string const& message)
    {
        if (!condition) throw std::runtime_error(message);
    }

    // Restores an environment variable on scope exit so a failing run cannot
    // leak test configuration into later groups in the same process.
    struct ScopedEnvVar
    {
        char const* name;
        ScopedEnvVar(char const* n, std::string const& value) : name(n)
        {
            SetEnvironmentVariableA(name, value.c_str());
        }
        ~ScopedEnvVar() { SetEnvironmentVariableA(name, nullptr); }
    };

    // The workflow launches CLIs with a restricted Low-IL token, which cannot
    // write up to an ordinary Medium-IL file. Lower the log file's mandatory
    // label (same prerequisite turn_orchestration_tests applies to its trace).
    void AllowLowIntegrityWrite(fs::path const& file)
    {
        HANDLE const handle = CreateFileW(file.c_str(), GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        Require(handle != INVALID_HANDLE_VALUE, "create prompt log file");
        CloseHandle(handle);

        SID_IDENTIFIER_AUTHORITY mlAuth = SECURITY_MANDATORY_LABEL_AUTHORITY;
        PSID lowSid = nullptr;
        Require(AllocateAndInitializeSid(&mlAuth, 1, SECURITY_MANDATORY_LOW_RID,
            0, 0, 0, 0, 0, 0, 0, &lowSid) != FALSE, "allocate Low-IL SID");
        DWORD const aclBytes = static_cast<DWORD>(sizeof(ACL) + sizeof(SYSTEM_MANDATORY_LABEL_ACE) -
            sizeof(DWORD) + GetLengthSid(lowSid));
        std::vector<BYTE> saclBuf(aclBytes, 0);
        PACL sacl = reinterpret_cast<PACL>(saclBuf.data());
        Require(InitializeAcl(sacl, aclBytes, ACL_REVISION) != FALSE, "init prompt log SACL");
        Require(AddMandatoryAce(sacl, ACL_REVISION, 0, SYSTEM_MANDATORY_LABEL_NO_WRITE_UP, lowSid) != FALSE,
            "add Low-IL ACE to prompt log");
        DWORD const rc = SetNamedSecurityInfoW(const_cast<LPWSTR>(file.c_str()), SE_FILE_OBJECT,
            LABEL_SECURITY_INFORMATION, nullptr, nullptr, nullptr, sacl);
        FreeSid(lowSid);
        Require(rc == ERROR_SUCCESS, "apply Low-IL label to prompt log");
    }

    // Deterministic canonical UUIDv4-shaped identity (version and variant
    // nibbles set), so contract validators are exercised rather than bypassed.
    std::string Uuid(char const* seed)
    {
        unsigned long long h = 1469598103934665603ull;
        for (char const* p = seed; *p; ++p)
        {
            h ^= static_cast<unsigned char>(*p);
            h *= 1099511628211ull;
        }
        unsigned long long const a = h;
        unsigned long long const b = h * 6364136223846793005ull + 1442695040888963407ull;
        char buf[37];
        std::snprintf(buf, sizeof buf, "%08llx-%04llx-4%03llx-a%03llx-%012llx",
            a & 0xFFFFFFFFull, (a >> 32) & 0xFFFFull, (a >> 48) & 0x0FFFull,
            (b >> 8) & 0x0FFFull, b & 0xFFFFFFFFFFFFull);
        return std::string(buf);
    }

    delivery::OutboxEnvelope MakeEnvelope(std::string const& projectUuid, std::string const& operationId,
                                          char const* seed, std::uint64_t sequence)
    {
        delivery::OutboxEnvelope envelope;
        envelope.envelopeId = Uuid(seed);
        envelope.messageClass = "TASK_CONTROL";
        envelope.sender = "controller";
        envelope.recipients = { "hermes-agent" };
        envelope.projectId = projectUuid;
        envelope.approvedEpoch = "1";
        envelope.operationId = operationId;
        std::string const effectSeed = std::string(seed) + ".effect";
        envelope.effectId = Uuid(effectSeed.c_str());
        envelope.orderingScope = "project:" + projectUuid;
        envelope.sequence = sequence;
        std::string const correlationSeed = std::string(seed) + ".correlation";
        envelope.correlationId = Uuid(correlationSeed.c_str());
        envelope.payloadType = "task.control.v1";
        // Already canonical: one key, no whitespace.
        envelope.payload = "{\"a\":1}";
        envelope.payloadDigest = Sha256Hex(envelope.payload).value();
        envelope.createdAtUtc = "2026-12-16T09:00:00.000Z";
        return envelope;
    }

    // Models the window's Send state and the two steps it performs
    // (MainWindow.xaml.cpp SubmitAsync: StageSubmission then SaveContribution).
    // `withholdReceipt` is the modelled MAYASABA_TEST_WITHHOLD_RECEIPT_ONCE hook:
    // the durable commit has happened, but the outcome is presented as Unknown
    // and pendingAttemptId/pendingAttemptBody stay locked. The WinUI window is
    // not constructed by this headless test; the Storage calls are the
    // production ones.
    struct SendAttempt
    {
        std::string submissionId;
        std::string body;
        bool receiptAdopted{ false };
    };

    SaveDisposition SendThroughProductionSequence(Storage& storage, std::string const& projectId,
                                                  SendAttempt& attempt, bool withholdReceipt)
    {
        attempt.submissionId = storage.StageSubmission(projectId, attempt.submissionId, attempt.body);
        SaveContributionDetail detail;
        auto const disposition = storage.SaveContribution(projectId, attempt.submissionId, attempt.body, {}, detail);
        if (withholdReceipt && disposition == SaveDisposition::Saved)
        {
            attempt.receiptAdopted = false;
            return SaveDisposition::Unknown;
        }
        attempt.receiptAdopted =
            (disposition == SaveDisposition::Saved || disposition == SaveDisposition::Duplicate);
        return disposition;
    }

    void TestW1_EndToEndRequestToDelivery()
    {
        std::cout << "[W-1] Starting complete headless WorkflowCoordinator request-to-delivery test...\n";
        TempEnv env("w1");
        Storage storage(env.dbPath);
        auto const detections = PinAndDetectMockClis(storage, env.mockCliExe);
        auto const project = CreateAndBindProject(storage, env.projectDir, "Workflow W1 Project");
        fs::path const cliLogPath = env.root / "mock-cli.log";
        AllowLowIntegrityWrite(cliLogPath);
        ScopedEnvVar const cliLogEnv("MAYASABA_MOCK_CLI_LOG", cliLogPath.string());

        TurnOrchestrator orch(storage);
        orch.ReconcileOnLaunch();
        WorkflowCoordinator wf(storage, orch);
        wf.ReconcileOnLaunch();

        auto const startOut = orch.ExplicitStart(project.id, detections);
        assert(startOut.ok && "ExplicitStart must succeed");

        auto const contrib = SaveUserContribution(storage, project.id, "Create notes.md summarizing the project plan.");

        // Turn 0
        auto const turnOut = orch.ExecuteTurn(project.id, contrib, detections);
        assert(turnOut.completed && turnOut.reply.has_value() && "Turn 0 must complete with 3-agent reply");

        // Workflow Steps 1-4 (Intake -> Council -> AWAITING_PLAN_APPROVAL)
        auto const planOut = wf.StartWorkflowFromContribution(
            project.id, contrib, detections, validation::WorkKind::DocumentReport);
        if (!planOut.ok || !planOut.awaitingPlanApproval)
        {
            throw std::runtime_error("StartWorkflowFromContribution failed: phase=" + planOut.phase +
                " err=" + planOut.errorEn + " msg=" + planOut.messageEn);
        }

        // Rebuttal prompts are observable through mock_cli's invocation log.
        // Each author must receive BOTH critiques directed at them, with the
        // critique's own summary, failure condition and falsifiable check; the
        // defect showed only the first critique and none of its text.
        {
            std::ifstream log(cliLogPath, std::ios::binary);
            Require(log.good(), "mock CLI prompt log was not written: " + cliLogPath.string());
            std::ostringstream logBuf;
            logBuf << log.rdbuf();
            std::string const logText = logBuf.str();
            std::string const marker = "[MAYASABA_STAGE:COUNCIL_REBUTTAL]";
            auto countIn = [](std::string const& text, std::string const& needle) {
                int n = 0;
                for (std::size_t at = 0; (at = text.find(needle, at)) != std::string::npos; at += needle.size()) ++n;
                return n;
            };
            int rebuttalPrompts = 0;
            for (std::size_t pos = 0; (pos = logText.find(marker, pos)) != std::string::npos; pos += marker.size())
            {
                std::size_t const lineEnd = logText.find('\n', pos);
                std::string const segment = logText.substr(pos, lineEnd == std::string::npos ? std::string::npos : lineEnd - pos);
                Require(countIn(segment, "DirectedCritiques: 2") == 1,
                    "rebuttal prompt did not state both directed critiques");
                Require(countIn(segment, "SummaryEn: ") == 2,
                    "rebuttal prompt did not include both critique summaries");
                Require(countIn(segment, "FailureConditionEn: ") == 2,
                    "rebuttal prompt did not include both failure conditions");
                Require(countIn(segment, "FalsifiableCheckEn: ") == 2,
                    "rebuttal prompt did not include both falsifiable checks");
                ++rebuttalPrompts;
            }
            Require(rebuttalPrompts == 3, "expected exactly one rebuttal prompt per author");
        }

        // Workflow Steps 5-6 -> Task Execution -> Validation -> Atomic Publication -> Delivery
        auto const execOut = wf.ApprovePlanAndExecute(project.id, planOut.workflowId, detections);
        if (!execOut.ok || !execOut.delivered)
        {
            throw std::runtime_error("ApprovePlanAndExecute failed: phase=" + execOut.phase +
                " err=" + execOut.errorEn + " msg=" + execOut.messageEn);
        }
        assert(execOut.phase == "DELIVERED");
        assert(execOut.deliverySummary.has_value());
        assert(execOut.deliverySummary->disposition == "PUBLISHED");

        // Verify published file on canonical project root
        fs::path const publishedFile = env.projectDir / "notes.md";
        assert(fs::exists(publishedFile) && "Published notes.md must exist on canonical project root");

        // Verify Schema v7 durable rows
        assert(!storage.LoadWorkflowRuns(project.id, false).empty());
        assert(!storage.LoadTasks(project.id).empty());
        assert(storage.LoadTasks(project.id).front().state == "COMPLETED");
        assert(!storage.LoadLeases(project.id).empty());
        assert(storage.LoadLeases(project.id).front().state == "RELEASED");
        assert(!storage.LoadEvidenceManifests(project.id).empty());
        assert(!storage.LoadValidationVerdicts(project.id).empty());
        assert(storage.LoadValidationVerdicts(project.id).front().allBlockingPassed);
        assert(!storage.LoadPublicationJournals(project.id).empty());
        assert(storage.LoadPublicationJournals(project.id).front().state == "PUBLISHED");
        assert(!storage.LoadDeliverySummaries(project.id).empty());

        // Dependency-gated execution: every TaskContract of the authorized
        // revision is materialized before anything runs, and the delivered task
        // is the plan's task.
        //
        // RECORDED LIMIT, not a pass: this revision holds exactly one task
        // contract because ApprovePlanAndExecute drafts one, and an intra-plan
        // dependency cannot be expressed end-to-end at all -- PlanSyncService
        // mints each draft's taskId during authorization, so a later draft has
        // no identity to name an earlier one. Multi-task materialization and
        // eligibility order are covered at the Task/DAG Engine level by
        // task_dependency_tests.cpp.
        auto const authorizedReq = wf.GetEngineeringRequest(planOut.requestId);
        assert(authorizedReq.has_value() && authorizedReq->graphRevision.has_value());
        auto const& planTasks = authorizedReq->graphRevision->taskContracts;
        assert(!planTasks.empty());

        auto const durableTasks = storage.LoadTasks(project.id);
        assert(durableTasks.size() == planTasks.size());
        for (auto const& planTask : planTasks)
        {
            auto const it = std::find_if(durableTasks.begin(), durableTasks.end(),
                [&](TaskRecord const& row) { return row.taskId == planTask.taskId; });
            assert(it != durableTasks.end() && "Every plan task must be materialized as a durable TaskRecord");
            assert(it->state == "COMPLETED");
            assert(it->graphRevision == planTask.graphRevision);
            assert(it->taskContractDigest == planTask.contractDigest);

            TaskRecord materialized;
            assert(mayasaba::taskview::ApplyPlanDependencies(materialized, planTask.dependencyTaskIds).applied);
            assert(it->dependenciesJson == materialized.dependenciesJson);
        }
        assert(execOut.taskId == planTasks.front().taskId);

        std::cout << "[W-1] PASSED\n";
    }

    void TestW2_MidWorkInterruptAndRestartRecovery()
    {
        std::cout << "[W-2] Starting mid-work interruption & restart recovery test...\n";
        TempEnv env("w2");
        std::string projectId;
        std::string workflowId;
        std::string taskId;
        std::uint64_t preCrashFence = 0;

        // Phase 1: Run until mid-work interruption
        {
            Storage storage(env.dbPath);
            auto const detections = PinAndDetectMockClis(storage, env.mockCliExe);
            auto const project = CreateAndBindProject(storage, env.projectDir, "Workflow W2 Project");
            projectId = project.id;

            TurnOrchestrator orch(storage);
            orch.ReconcileOnLaunch();
            WorkflowCoordinator wf(storage, orch);
            wf.ReconcileOnLaunch();

            auto const startOut = orch.ExplicitStart(projectId, detections);
            assert(startOut.ok);

            auto const contrib = SaveUserContribution(storage, projectId, "Create notes.md with crash recovery verification.");
            auto const planOut = wf.StartWorkflowFromContribution(
                projectId, contrib, detections, validation::WorkKind::DocumentReport);
            assert(planOut.ok && planOut.awaitingPlanApproval);
            workflowId = planOut.workflowId;

            SetEnvironmentVariableA("MAYASABA_TEST_INTERRUPT_MID_WORK_ONCE", "1");
            auto const intOut = wf.ApprovePlanAndExecute(projectId, workflowId, detections);
            SetEnvironmentVariableA("MAYASABA_TEST_INTERRUPT_MID_WORK_ONCE", nullptr);
            assert(!intOut.ok && intOut.interrupted && "ApprovePlanAndExecute must interrupt mid-work");

            auto const tasks = storage.LoadTasks(projectId);
            assert(tasks.size() == 1 && tasks[0].state == "RUNNING");
            taskId = tasks[0].taskId;
            auto const leases = storage.LoadLeases(projectId);
            assert(leases.size() == 1 && leases[0].state == "ACTIVE");
            preCrashFence = leases[0].fencingVersion;
        }

        // Phase 2: Reopen Storage (simulating process restart) -> ReconcileOnLaunch -> ResumeWorkflow
        {
            Storage storage(env.dbPath);
            auto const detections = PinAndDetectMockClis(storage, env.mockCliExe);

            TurnOrchestrator orch(storage);
            orch.ReconcileOnLaunch();
            WorkflowCoordinator wf(storage, orch);
            wf.ReconcileOnLaunch();

            auto const tasks = storage.LoadTasks(projectId);
            assert(tasks.size() == 1 && tasks[0].state == "BLOCKED");
            auto const leases = storage.LoadLeases(projectId);
            assert(leases.size() == 1 && leases[0].state == "EXPIRED" && leases[0].fenced);

            // Verify bumped fencing watermark & stale-fence rejection
            std::string fenceErr;
            assert(!wf.ValidateTaskFencingVersion(projectId, taskId, preCrashFence, &fenceErr) &&
                "Stale pre-crash fencingVersion must be rejected");

            auto const wfRun = storage.GetWorkflowRun(workflowId);
            assert(wfRun && wfRun->phase == "INTERRUPTED");

            // Explicit Start + ResumeWorkflow
            auto const startOut = orch.ExplicitStart(projectId, detections);
            assert(startOut.ok);

            auto const resumeOut = wf.ResumeWorkflow(projectId, workflowId, detections);
            if (!resumeOut.ok || !resumeOut.delivered)
            {
                throw std::runtime_error("ResumeWorkflow failed: phase=" + resumeOut.phase +
                    " err=" + resumeOut.errorEn + " msg=" + resumeOut.messageEn);
            }
            assert(resumeOut.phase == "DELIVERED");
            assert(fs::exists(env.projectDir / "notes.md"));

            auto const finalLeases = storage.LoadLeases(projectId);
            assert(finalLeases.size() == 2);
            bool foundHigherFenceReleased = false;
            for (auto const& l : finalLeases)
            {
                if (l.state == "RELEASED" && l.fencingVersion > preCrashFence)
                {
                    foundHigherFenceReleased = true;
                }
            }
            assert(foundHigherFenceReleased && "Resumed attempt must use fencingVersion strictly above pre-crash fence");
        }

        std::cout << "[W-2] PASSED\n";
    }

    // ----------------------------------------------------------------------
    // P-1: contribution commit, command receipt and outbox delivery.
    // No CLI: Storage's owner-transaction protocol only.
    // ----------------------------------------------------------------------
    void TestP1_CommandReceiptAndOutboxDelivery()
    {
        std::cout << "[P-1] Command receipt, outbox delivery and idempotent replay (no CLI)...\n";
        TempEnv env("p1");
        std::string const projectId = Uuid("p1.project");
        std::string const envelopeProject = Uuid("p1.envelope.project");
        std::string const orderingScope = "project:" + envelopeProject;
        std::string const operationId = Uuid("p1.operation");
        std::string originalReceiptId;
        delivery::OutboxEnvelope first;

        {
            Storage storage(env.dbPath);
            Require(storage.BindProject(projectId, "P1 Project", WideToUtf8(env.projectDir.wstring())) == projectId,
                "BindProject returns the project identity");

            first = MakeEnvelope(envelopeProject, operationId, "p1.envelope-1", 1);
            CommandCommit commit;
            commit.operationId = operationId;
            commit.commandId = Uuid("p1.command-1");
            commit.canonicalRequestBytes = "{\"send\":\"first\"}";
            commit.owner = "message-contribution-service";
            commit.recordedAtUtc = "2026-12-16T09:00:00.000Z";
            commit.eventIds = { Uuid("p1.event-1") };
            commit.envelopes = { first };
            int mutationCalls = 0;
            // The owner mutation runs inside Storage's transaction while Storage
            // holds its mutex, so it must not call back into Storage.
            commit.applyMutation = [&](std::string& recordId, std::string& version)
            {
                ++mutationCalls;
                recordId = Uuid("p1.record-1");
                version = "1";
            };

            auto const committed = storage.CommitCommand(commit);
            Require(committed.resultKind == delivery::ResultKind::Committed, "a new command identity commits");
            Require(mutationCalls == 1, "the owner mutation runs exactly once");
            Require(committed.resultRecordId == Uuid("p1.record-1") && committed.resultRecordVersion == "1",
                "a COMMITTED receipt carries the mutation's record identity and version");
            Require(committed.eventIds.size() == 1, "the receipt records the produced event identity");
            originalReceiptId = committed.receiptId;

            auto const queued = storage.QueuedOutbox(envelopeProject);
            Require(queued.size() == 1 && queued[0].envelopeId == first.envelopeId,
                "the causal envelope is queued in the same commit");
            Require(storage.LastDeliveredSequence(orderingScope) == 0,
                "a queued envelope is not a delivered one");

            // Same identity, same canonical bytes: a DUPLICATE applying nothing.
            auto const duplicate = storage.CommitCommand(commit);
            Require(duplicate.resultKind == delivery::ResultKind::Duplicate,
                "an identical replay is a DUPLICATE, not a second commit");
            Require(mutationCalls == 1, "a duplicate never re-runs the owner mutation");
            Require(duplicate.originalReceiptId == originalReceiptId, "the duplicate links the original receipt");
            Require(duplicate.originalReceiptDigest.size() == 64,
                "the duplicate carries the original request digest");
            Require(storage.ReceiptForOperation(operationId)->resultKind == delivery::ResultKind::Committed,
                "the operation's receipt is still the original commit");
            Require(storage.QueuedOutbox(envelopeProject).size() == 1, "a duplicate adds no envelope");

            // Same identity, different canonical bytes: refused, nothing applied.
            CommandCommit conflicting = commit;
            conflicting.commandId = Uuid("p1.command-conflict");
            conflicting.canonicalRequestBytes = "{\"send\":\"second\"}";
            int conflictCalls = 0;
            conflicting.applyMutation = [&](std::string&, std::string&) { ++conflictCalls; };
            auto const conflict = storage.CommitCommand(conflicting);
            Require(conflict.resultKind == delivery::ResultKind::Refused,
                "one identity with different request bytes is refused");
            Require(conflict.errorCode == "IDEMPOTENCY_CONFLICT", "the refusal names the idempotency conflict");
            Require(conflictCalls == 0, "the refused command applies nothing");
            Require(storage.ReceiptForOperation(operationId)->receiptId == originalReceiptId,
                "a refused replay does not rewrite the original receipt");
            Require(storage.QueuedOutbox(envelopeProject).size() == 1, "a refused command leaks no envelope");

            // A mutation that throws rolls back the envelope and records REFUSED.
            delivery::OutboxEnvelope const second =
                MakeEnvelope(envelopeProject, Uuid("p1.operation-throw"), "p1.envelope-2", 2);
            CommandCommit throwing;
            throwing.operationId = Uuid("p1.operation-throw");
            throwing.commandId = Uuid("p1.command-throw");
            throwing.canonicalRequestBytes = "{\"send\":\"throwing\"}";
            throwing.owner = "message-contribution-service";
            throwing.recordedAtUtc = "2026-12-16T09:01:00.000Z";
            throwing.eventIds = { Uuid("p1.event-throw") };
            throwing.envelopes = { second };
            throwing.applyMutation = [](std::string&, std::string&)
            { throw std::runtime_error("precondition failed"); };
            auto const refusedMutation = storage.CommitCommand(throwing);
            Require(refusedMutation.resultKind == delivery::ResultKind::Refused,
                "a throwing mutation records a REFUSED receipt");
            Require(refusedMutation.errorCode == "PRECONDITION_FAILED",
                "the refusal carries the mutation's cause");
            Require(refusedMutation.physicalOutcome == "NOT_STARTED",
                "a refused command claims no physical effect");
            Require(storage.QueuedOutbox(envelopeProject).size() == 1,
                "the throwing command's envelope was rolled back");

            // Delivery bookkeeping: only an acknowledgement advances delivery.
            Require(storage.MarkEnvelopeDispatched(first.envelopeId), "the first dispatch is recorded");
            Require(!storage.MarkEnvelopeDispatched(first.envelopeId),
                "a second dispatch of one envelope is not a second delivery");
            Require(storage.QueuedOutbox(envelopeProject).empty(), "a dispatched envelope leaves the queue");
            Require(storage.LastDeliveredSequence(orderingScope) == 1, "the delivered sequence advances");

            Require(storage.AdmitInboxEnvelope(first), "the receiver admits the envelope durably");
            Require(!storage.AdmitInboxEnvelope(first),
                "a redelivery of one envelope id is a no-op, not an error");
        }

        {
            Storage reopened(env.dbPath);
            auto const receipt = reopened.ReceiptForOperation(operationId);
            Require(receipt.has_value() && receipt->resultKind == delivery::ResultKind::Committed,
                "the command receipt survives a restart");
            Require(receipt->receiptId == originalReceiptId,
                "the receipt read after restart is the one that was written");
            Require(!receipt->resultKindUnreadable && !receipt->retryKindUnreadable,
                "a registered receipt reads back without unreadable fields");
            Require(!reopened.AdmitInboxEnvelope(first),
                "the durable inbox admission survives, so redelivery is still a duplicate");
            Require(reopened.LastDeliveredSequence(orderingScope) == 1,
                "the delivered sequence survives the restart");
            Require(!reopened.ReceiptForOperation(Uuid("p1.never-issued")).has_value(),
                "a missing receipt is an unknown outcome, never 'nothing happened'");
        }
    }

    // ----------------------------------------------------------------------
    // P-2: post-commit receipt loss through the Send/reconcile sequence.
    // The Send half is Storage-only; the final projection uses a controlled CLI.
    // ----------------------------------------------------------------------
    void TestP2_PostCommitReceiptLossReconciliation()
    {
        std::cout << "[P-2] Post-commit receipt loss: identity preserved, reconciled, one contribution and one reply "
                     "(controlled CLI: mock_cli)...\n";
        TempEnv env("p2");
        Storage storage(env.dbPath);
        auto const detections = PinAndDetectMockClis(storage, env.mockCliExe);
        auto const project = CreateAndBindProject(storage, env.projectDir, "P2 Receipt Loss");
        TurnOrchestrator orch(storage);
        orch.ReconcileOnLaunch();
        Require(orch.ExplicitStart(project.id, detections).ok, "ExplicitStart must succeed");

        SendAttempt attempt;
        attempt.submissionId = NewUuid();
        attempt.body = "Summarize the pending receipt without losing this draft.";
        std::string const originalSubmission = attempt.submissionId;
        std::string const originalBody = attempt.body;
        // The composer autosaves the draft before Send.
        storage.SaveDraft(project.id, attempt.body);

        auto const withheld = SendThroughProductionSequence(storage, project.id, attempt, true);
        Require(withheld == SaveDisposition::Unknown,
            "the withheld receipt is presented as an unknown outcome");
        Require(!attempt.receiptAdopted, "the UI has not adopted a receipt");
        Require(attempt.submissionId == originalSubmission && attempt.body == originalBody,
            "the same submission identity and the full draft are preserved");
        Require(!storage.LoadChatTurnBySubmission(attempt.submissionId).has_value(),
            "no turn is allocated before a receipt is adopted");
        Require(storage.Project(project.id)->draft.empty(),
            "the commit cleared the store draft; the preserved draft is the window's pending body");

        // Reconcile through the SAME identity and body (ReconcileSubmission ->
        // SubmitAsync); the store answers with the outcome it already holds.
        auto const reconciled = SendThroughProductionSequence(storage, project.id, attempt, false);
        Require(reconciled == SaveDisposition::Duplicate,
            "reconciliation returns the already-committed outcome as a duplicate");
        Require(attempt.receiptAdopted, "the reconciled receipt is adopted");
        Require(attempt.submissionId == originalSubmission, "reconciliation creates no new identity");

        ContributionsQuery query;
        query.projectId = project.id;
        query.limit = 50;
        auto const page = storage.ContributionsPaged(query);
        Require(page.items.size() == 1, "exactly one contribution exists after reconciliation");
        Require(page.items[0].submissionId == originalSubmission && page.items[0].body == originalBody,
            "the single contribution is the preserved identity and text");

        // One final projection, then a replay that must not duplicate it.
        auto const turn = orch.EnsureTurnAllocated(project.id, page.items[0]);
        auto const firstReply = orch.ExecuteTurn(project.id, page.items[0], detections);
        Require(firstReply.completed && firstReply.reply.has_value(), "the reconciled turn finalizes once");

        auto const replayTurn = orch.EnsureTurnAllocated(project.id, page.items[0]);
        auto const replayReply = orch.ExecuteTurn(project.id, page.items[0], detections);
        Require(replayTurn.turnId == turn.turnId, "the replay resolves the same turn");
        Require(replayReply.completed && replayReply.reply.has_value() &&
            replayReply.reply->replyId == firstReply.reply->replyId,
            "the replay returns the same finalized reply");
        Require(storage.LoadChatTurns(project.id).size() == 1, "exactly one turn exists");
        Require(storage.LoadConsolidatedReplies(project.id).size() == 1, "exactly one final reply exists");
        Require(storage.ContributionsPaged(query).items.size() == 1, "exactly one contribution remains");
    }

    // ----------------------------------------------------------------------
    // P-3: CLI response, writer draft, both peer reviews and final reply.
    // Controlled CLI.
    // ----------------------------------------------------------------------
    void TestP3_ResponseDraftReviewAndReplyPersistence()
    {
        std::cout << "[P-3] CLI response, draft, peer-review and final reply persistence "
                     "(controlled CLI: mock_cli)...\n";
        TempEnv env("p3");
        Storage storage(env.dbPath);
        auto const detections = PinAndDetectMockClis(storage, env.mockCliExe);
        auto const project = CreateAndBindProject(storage, env.projectDir, "P3 Persistence");
        TurnOrchestrator orch(storage);
        orch.ReconcileOnLaunch();
        Require(orch.ExplicitStart(project.id, detections).ok, "ExplicitStart must succeed");

        auto const c0 = SaveUserContribution(storage, project.id, "First persistence prompt.");
        auto const t0 = orch.ExecuteTurn(project.id, c0, detections);
        Require(t0.completed && t0.reply.has_value(), "turn 0 must finalize");

        auto const turns = storage.LoadChatTurns(project.id);
        Require(turns.size() == 1, "exactly one durable turn");
        Require(turns[0].state == "COMPLETED", "the turn is recorded COMPLETED");
        Require(turns[0].turnOrdinal == 0 && turns[0].writerCli == "hermes",
            "ordinal zero selects Hermes as the rotating writer");

        auto const responses = storage.LoadAgentChatResponses(t0.turn.turnId);
        Require(responses.size() == 3, "one durable response per CLI");
        std::set<std::string> cliKeys;
        for (auto const& response : responses)
        {
            Require(response.status == "ACCEPTED", "each independent response is ACCEPTED");
            Require(response.bodyDigest == Sha256Hex(response.body).value(),
                "the stored digest is the digest of the stored body");
            Require(response.contextDigest == t0.turn.contextDigest,
                "every response belongs to the turn's context");
            cliKeys.insert(response.cliKey);
        }
        Require(cliKeys.size() == 3, "three distinct CLIs, no duplicate or self participant");

        auto const drafts = storage.LoadChatReplyDrafts(t0.turn.turnId);
        Require(drafts.size() == 1 && drafts[0].revisionNum == 0,
            "one initial draft when no blocking objection is raised");
        Require(drafts[0].writerCli == "hermes", "the rotating writer drafts");
        auto const reviews = storage.LoadChatReplyReviews(drafts[0].draftId);
        Require(reviews.size() == 2, "both non-writer peers review");
        for (auto const& review : reviews)
        {
            Require(review.reviewerCli != "hermes", "a peer never reviews itself");
            Require(review.draftDigest == drafts[0].bodyDigest,
                "each review binds the exact reviewed draft digest");
            Require(review.disposition == "APPROVED", "finalization requires both approvals");
        }

        auto const replies = storage.LoadConsolidatedReplies(project.id);
        Require(replies.size() == 1, "exactly one finalized primary reply");
        auto const& reply = replies[0];
        Require(reply.turnId == t0.turn.turnId, "the reply belongs to the turn");
        Require(reply.finalDraftId == drafts[0].draftId && reply.finalDraftDigest == drafts[0].bodyDigest,
            "the reply binds the exact final draft and digest");
        Require(reply.body == drafts[0].body, "the reply body is the reviewed draft body");
        Require(reply.writerCli == "hermes", "the reply records its writer");
        for (auto const& response : responses)
            Require(reply.responseIdsJson.find(response.responseId) != std::string::npos,
                "the reply references every independent response");
        for (auto const& review : reviews)
            Require(reply.reviewIdsJson.find(review.reviewId) != std::string::npos,
                "the reply references both peer reviews");

        // Replay of a finalized turn is idempotent.
        auto const replay = orch.ExecuteTurn(project.id, c0, detections);
        Require(replay.completed && replay.reply.has_value() && replay.reply->replyId == reply.replyId,
            "a replay returns the same finalized reply");
        Require(storage.LoadChatTurns(project.id).size() == 1, "a replay creates no second turn");
        Require(storage.LoadConsolidatedReplies(project.id).size() == 1, "a replay creates no second reply");

        // Writer rotation is durable and project-local.
        auto const c1 = SaveUserContribution(storage, project.id, "Second prompt for rotation.");
        auto const t1 = orch.ExecuteTurn(project.id, c1, detections);
        Require(t1.completed && t1.turn.turnOrdinal == 1 && t1.turn.writerCli == "kilo-code",
            "ordinal one rotates the writer to Kilo Code");
        auto const c2 = SaveUserContribution(storage, project.id, "Third prompt for rotation.");
        auto const t2 = orch.ExecuteTurn(project.id, c2, detections);
        Require(t2.completed && t2.turn.turnOrdinal == 2 && t2.turn.writerCli == "claude-code",
            "ordinal two rotates the writer to Claude Code");
        Require(storage.LoadConsolidatedReplies(project.id).size() == 3,
            "one finalized reply per completed turn");

        // A refused reply is recorded, never finalized.
        auto const c3 = SaveUserContribution(storage, project.id,
            "Check the language gate TRIGGER_NON_ENGLISH rejection.");
        auto const t3 = orch.ExecuteTurn(project.id, c3, detections);
        Require(!t3.completed && !t3.reply.has_value(), "a non-English reply is never finalized");
        Require(t3.turn.state == "BLOCKED", "the turn records BLOCKED");
        Require(!t3.turn.failureReason.empty(), "the block carries a precise reason");
        Require(storage.LoadChatReplyDrafts(t3.turn.turnId).empty(), "no draft survives a language block");
        bool sawLanguageBlocked = false;
        for (auto const& response : storage.LoadAgentChatResponses(t3.turn.turnId))
            if (response.status == "LANGUAGE_BLOCKED") sawLanguageBlocked = true;
        Require(sawLanguageBlocked, "the refusal is persisted per response, not silently dropped");
        Require(storage.LoadConsolidatedReplies(project.id).size() == 3,
            "the blocked turn adds no reply");
    }

    // ----------------------------------------------------------------------
    // P-4: process interruption by Stop, then restart recovery.
    // Controlled CLI (TRIGGER_HANG makes the child sleep until cancelled).
    // ----------------------------------------------------------------------
    void TestP4_StopInterruptionAndRestart()
    {
        std::cout << "[P-4] Stop during an in-flight CLI, then restart recovery (controlled CLI: mock_cli)...\n";
        TempEnv env("p4");
        Storage storage(env.dbPath);
        auto const detections = PinAndDetectMockClis(storage, env.mockCliExe);
        auto const project = CreateAndBindProject(storage, env.projectDir, "P4 Stop");
        TurnOrchestrator orch(storage);
        orch.ReconcileOnLaunch();
        Require(orch.ExplicitStart(project.id, detections).ok, "ExplicitStart must succeed");

        // A first, completing turn observes the native handshake and records
        // IDLE. Only then is the hanging turn an IDLE -> BUSY operation, which is
        // the state Stop is meant to interrupt. (A first launch stays STARTING
        // until its reply is observed, by design.)
        auto const warmContribution = SaveUserContribution(storage, project.id, "Warm-up question.");
        Require(orch.ExecuteTurn(project.id, warmContribution, detections).completed,
            "a completing turn observes the session handshake");

        auto const repliesBeforeHang = storage.LoadConsolidatedReplies(project.id).size();
        auto const hangContribution = SaveUserContribution(storage, project.id,
            "Check immediate Stop TRIGGER_HANG cancellation.");
        TurnOutcome hangOutcome;
        std::thread worker([&] { hangOutcome = orch.ExecuteTurn(project.id, hangContribution, detections); });

        // Bounded poll for the state Stop is meant to interrupt, rather than a
        // fixed sleep that would turn scheduling jitter into a product failure.
        bool reachedBusy = false;
        try
        {
            auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while (std::chrono::steady_clock::now() < deadline)
            {
                for (auto const& session : storage.LoadAgentSessions(project.id))
                    if (session.state == "BUSY") reachedBusy = true;
                if (reachedBusy) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
        catch (...)
        {
            orch.ExplicitStop(project.id);
            worker.join();
            throw;
        }
        if (!reachedBusy)
        {
            // Join before reporting: a joinable std::thread destructor terminates.
            orch.ExplicitStop(project.id);
            worker.join();
            throw std::runtime_error("a CLI session reaches BUSY before Stop is issued");
        }

        // BUSY is recorded just before the CLI is launched, so also observe the
        // actual child process before Stop. Without this, Stop can race process
        // registration and measure zero cancelled trees on a healthy run.
        bool childObserved = false;
        {
            auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while (std::chrono::steady_clock::now() < deadline && !childObserved)
            {
                HANDLE const snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
                if (snap != INVALID_HANDLE_VALUE)
                {
                    PROCESSENTRY32W entry{};
                    entry.dwSize = sizeof(entry);
                    if (Process32FirstW(snap, &entry))
                    {
                        do
                        {
                            if (entry.th32ParentProcessID == GetCurrentProcessId() &&
                                std::wstring(entry.szExeFile).find(L"mock_cli") != std::wstring::npos)
                            {
                                childObserved = true;
                                break;
                            }
                        } while (Process32NextW(snap, &entry));
                    }
                    CloseHandle(snap);
                }
                if (!childObserved) std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
        if (!childObserved)
        {
            orch.ExplicitStop(project.id);
            worker.join();
            throw std::runtime_error("the hanging CLI child is observed before Stop");
        }

        auto const stopStarted = std::chrono::steady_clock::now();
        auto const stop = orch.ExplicitStop(project.id);
        worker.join();
        auto const stopElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - stopStarted).count();

        Require(stop.ok && stop.cancelledTrees >= 1, "ExplicitStop cancels the active child process tree");
        Require(stopElapsedMs < 5000, "Stop terminates the child promptly instead of waiting for the hang");
        Require(hangOutcome.stopped && !hangOutcome.completed, "a stopped turn is not finalized");
        Require(!hangOutcome.reply.has_value(), "a stopped turn produces no reply");
        Require(!orch.IsProjectStarted(project.id), "Stop revokes Start permission");
        for (auto const& session : storage.LoadAgentSessions(project.id))
        {
            Require(session.stopHold, "every session retains the durable stop hold");
            Require(session.state == "STOPPED", "every session is recorded STOPPED");
        }
        Require(storage.LoadConsolidatedReplies(project.id).size() == repliesBeforeHang,
            "Stop fabricates no reply");

        // Restart: a new orchestrator, reconciliation, no inherited permission.
        TurnOrchestrator restarted(storage);
        restarted.ReconcileOnLaunch();
        Require(!restarted.IsProjectStarted(project.id), "a restarted instance inherits no Start permission");
        auto const afterRestart = SaveUserContribution(storage, project.id, "After restart, before Start.");
        auto const heldAfterRestart = restarted.ExecuteTurn(project.id, afterRestart, detections);
        Require(!heldAfterRestart.completed && heldAfterRestart.waitingForStart,
            "after Stop and restart, turns wait for a fresh ExplicitStart");

        Require(restarted.ExplicitStart(project.id, detections).ok, "fresh ExplicitStart succeeds after restart");
        auto const recovered = restarted.ExecuteTurn(project.id, afterRestart, detections);
        Require(recovered.completed && recovered.reply.has_value(),
            "the recovered project runs a new turn cleanly");
    }

    // ----------------------------------------------------------------------
    // P-5: project switching isolation (drafts, pending sends, Start scope).
    // Storage half no CLI; Start/turn half controlled CLI.
    // ----------------------------------------------------------------------
    void TestP5_ProjectSwitchingIsolation()
    {
        std::cout << "[P-5] Project switching: per-project drafts, pending sends and Start scope "
                     "(controlled CLI for the turn half)...\n";
        TempEnv env("p5");
        fs::path const dirA = env.root / "project-a";
        fs::path const dirB = env.root / "project-b";
        fs::create_directories(dirA);
        fs::create_directories(dirB);

        Storage storage(env.dbPath);
        auto const detections = PinAndDetectMockClis(storage, env.mockCliExe);
        auto const projectA = CreateAndBindProject(storage, dirA, "Project A");
        auto const projectB = CreateAndBindProject(storage, dirB, "Project B");

        // Drafts are per project.
        storage.SaveDraft(projectA.id, "draft for A");
        storage.SaveDraft(projectB.id, "draft for B");
        Require(storage.Project(projectA.id)->draft == "draft for A", "A keeps its own draft");
        Require(storage.Project(projectB.id)->draft == "draft for B", "B keeps its own draft");

        // Pending submission identities are per project.
        std::string const pendingA = NewUuid();
        std::string const pendingB = NewUuid();
        storage.StageSubmission(projectA.id, pendingA, "pending text A");
        storage.StageSubmission(projectB.id, pendingB, "pending text B");
        Require(storage.Pending(projectA.id)->id == pendingA, "A holds its own pending submission");
        Require(storage.Pending(projectB.id)->id == pendingB, "B holds its own pending submission");

        SaveContributionDetail detailA;
        Require(storage.SaveContribution(projectA.id, pendingA, "pending text A", {}, detailA) ==
            SaveDisposition::Saved, "A's pending submission commits");
        Require(storage.Pending(projectB.id).has_value() &&
            storage.Pending(projectB.id)->id == pendingB,
            "committing in A leaves B's pending submission untouched");

        auto const contributionA = SaveUserContribution(storage, projectA.id, "Question for project A.");
        ContributionsQuery queryB;
        queryB.projectId = projectB.id;
        queryB.limit = 50;
        Require(storage.ContributionsPaged(queryB).items.empty(),
            "A's commit did not leak into B's history");

        SaveContributionDetail detailB;
        Require(storage.SaveContribution(projectB.id, pendingB, "pending text B", {}, detailB) ==
            SaveDisposition::Saved, "B's own pending submission commits later, independently");
        auto const contributionB = FindContribution(storage, projectB.id, pendingB);

        // Start is scoped to one project.
        TurnOrchestrator orch(storage);
        orch.ReconcileOnLaunch();
        Require(orch.ExplicitStart(projectA.id, detections).ok, "Start A succeeds");
        Require(!orch.IsProjectStarted(projectB.id), "Start A grants B nothing");
        Require(orch.EvaluateSwitchObservation(projectA.id) == SwitchObservation::Unknown,
            "admitted-but-not-launched sessions are not yet proven isolated, so a switch is not admitted");

        auto const heldB = orch.ExecuteTurn(projectB.id, contributionB, detections);
        Require(!heldB.completed && heldB.waitingForStart,
            "B's turn waits for its own Start even though A is started");

        auto const turnA = orch.ExecuteTurn(projectA.id, contributionA, detections);
        Require(turnA.completed && turnA.reply.has_value(), "A's turn runs under A's Start");
        Require(orch.EvaluateSwitchObservation(projectA.id) == SwitchObservation::IsolatedAndSupervised,
            "a completed turn leaves A isolated and supervised");
        Require(orch.EvaluateSwitchObservation(projectA.id, true) == SwitchObservation::Unknown,
            "a turn in flight makes isolation unknown, so a switch is refused");
        Require(orch.EvaluateSwitchObservation(projectB.id) == SwitchObservation::NoAdmittedSessions,
            "B has no admitted sessions to switch away from");

        Require(orch.ExplicitStart(projectB.id, detections).ok, "Start B succeeds independently");
        auto const turnB = orch.ExecuteTurn(projectB.id, contributionB, detections);
        Require(turnB.completed && turnB.reply.has_value(), "B's turn runs under B's Start");
        Require(orch.EvaluateSwitchObservation(projectB.id) == SwitchObservation::IsolatedAndSupervised,
            "B is isolated and supervised after its own turn");

        // Stop A does not touch B, and A must be Started again.
        Require(orch.ExplicitStop(projectA.id).ok, "Stop A succeeds");
        Require(orch.EvaluateSwitchObservation(projectA.id) == SwitchObservation::NoAdmittedSessions,
            "stopped A has no admitted sessions");
        Require(orch.EvaluateSwitchObservation(projectB.id) == SwitchObservation::IsolatedAndSupervised,
            "Stop A leaves B's supervision intact");
        Require(!orch.RevalidateProjectSessions(projectA.id, detections).valid,
            "A cannot reuse its stopped sessions without a fresh Start");
        Require(orch.RevalidateProjectSessions(projectB.id, detections).valid,
            "B's sessions still revalidate");
    }

    // ----------------------------------------------------------------------
    // P-6: session replacement through Handoff #9.
    // No CLI: HandoffManager + TaskDagEngine only.
    // ----------------------------------------------------------------------
    void TestP6_SessionReplacementHandoff()
    {
        std::cout << "[P-6] Session replacement through Handoff #9 (no CLI process)...\n";
        tasks::TaskDagEngine dag;
        handoff::HandoffManager manager;

        tasks::TaskContract task;
        task.taskId = "p6-task";
        task.projectId = "p6-project";
        task.approvedEpoch = 4;
        task.graphRevision = 2;
        task.snapshotDigest = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
        task.assignedCli = policy::CliId::ClaudeCode;
        task.writeScope = { L"src/p6.cpp" };
        task.blockingCriteriaIds = { "p6-criterion" };
        Require(dag.CreateTask(task).ok, "the task is created");
        Require(dag.AuthorizeTask(task.taskId, 1, 4).ok, "the task is authorized");
        Require(dag.EvaluateTaskDependencies(task.taskId).ok, "the task is ready");

        tasks::LeaseAdmissionContext admission;
        admission.projectId = task.projectId;
        admission.currentApprovedEpoch = 4;
        admission.currentGraphRevision = 2;
        admission.currentSnapshotDigest = task.snapshotDigest;
        admission.sessionId = "p6-source-session";
        admission.projectOpen = true;
        admission.startPermissionActive = true;
        admission.contextApplied = true;
        admission.barrierSatisfied = true;
        admission.confinementProven = true;
        admission.nowActiveMs = 1000;
        auto const sourceLease = dag.RequestAndGrantLease(task.taskId, admission);
        Require(sourceLease.ok && sourceLease.lease.has_value(), "the source session holds a lease");

        handoff::BeginHandoffCommand begin;
        begin.idempotencyKey = "p6-idem";
        begin.projectId = task.projectId;
        begin.cliId = policy::CliId::ClaudeCode;
        begin.sourceSessionId = admission.sessionId;
        begin.approvedEpoch = 4;
        begin.graphRevision = 2;
        begin.snapshotDigest = task.snapshotDigest;
        begin.affectedOperationIds = { task.taskId };
        begin.projectOpen = true;
        begin.startPermissionActive = true;
        begin.nowActiveMs = 1100;
        begin.timeoutMs = 2000;

        auto const begun = manager.BeginSessionHandoff(begin, dag);
        Require(begun.resultKind == handoff::ResultKind::Committed && begun.record.has_value(),
            "the handoff begins");
        Require(begun.record->state == handoff::HandoffState::FencingSource && begun.record->holdActive,
            "the scheduling hold is active while the source is fenced");
        Require(dag.HasSchedulingHold(task.projectId, policy::CliId::ClaudeCode),
            "Task/DAG observes the hold");
        Require(dag.GetLease(sourceLease.lease->leaseId)->fenced,
            "the source lease is fenced immediately, never transferred");

        auto const duplicate = manager.BeginSessionHandoff(begin, dag);
        Require(duplicate.resultKind == handoff::ResultKind::Duplicate &&
            duplicate.record->handoffId == begun.record->handoffId,
            "an identical begin replays the same handoff");
        handoff::BeginHandoffCommand competing = begin;
        competing.idempotencyKey = "p6-idem-other";
        Require(manager.BeginSessionHandoff(competing, dag).resultKind == handoff::ResultKind::Refused,
            "a competing replacement for the same project and CLI is refused");

        // An unresolved UNKNOWN outcome blocks the fence proof and keeps the hold.
        handoff::SourceFenceProof unresolved;
        unresolved.allAffectedLeasesFenced = true;
        unresolved.gatewaySourceRetired = true;
        unresolved.attributableEffectsCeasedOrRevoked = true;
        unresolved.hasUnresolvedUnknownOutcome = true;
        Require(manager.ConfirmSourceFenced(begun.record->handoffId, begun.record->recordVersion,
            unresolved, dag, 1200).resultKind == handoff::ResultKind::Refused,
            "an unresolved UNKNOWN outcome blocks fence confirmation");
        Require(manager.GetHandoff(begun.record->handoffId)->holdActive,
            "the refusal preserves the hold");
        Require(dag.ConfirmLeaseRevoked(sourceLease.lease->leaseId, true).ok,
            "the source lease is revoked with proof of effect cessation");

        handoff::SourceFenceProof fence = unresolved;
        fence.hasUnresolvedUnknownOutcome = false;
        auto const fenced = manager.ConfirmSourceFenced(
            begun.record->handoffId, begun.record->recordVersion, fence, dag, 1300);
        Require(fenced.resultKind == handoff::ResultKind::Committed &&
            fenced.record->state == handoff::HandoffState::AwaitingSuccessor,
            "the fence is confirmed once cessation is proven");

        handoff::SuccessorAttachmentProof successor;
        successor.successorSessionId = admission.sessionId; // same as source
        successor.projectId = task.projectId;
        successor.cliId = policy::CliId::ClaudeCode;
        successor.nativeProbePassed = true;
        successor.sessionHealthy = true;
        successor.sourceFenceVerified = true;
        successor.projectOpen = true;
        successor.startPermissionActive = true;
        Require(manager.AttachSuccessor(fenced.record->handoffId, fenced.record->recordVersion,
            successor, 1400).resultKind == handoff::ResultKind::Refused,
            "the source session cannot be its own successor");
        successor.successorSessionId = "p6-successor-session";
        auto const attached = manager.AttachSuccessor(
            fenced.record->handoffId, fenced.record->recordVersion, successor, 1500);
        Require(attached.resultKind == handoff::ResultKind::Committed &&
            attached.record->state == handoff::HandoffState::Synchronizing,
            "a distinct probed successor is attached");

        handoff::SuccessorContextProof context;
        context.successorSessionId = successor.successorSessionId;
        context.appliedEpoch = 4;
        context.appliedGraphRevision = 2;
        context.appliedSnapshotDigest = task.snapshotDigest;
        context.planApplied = true;
        context.affectedAllThreeBarrierSatisfied = true;
        context.evidenceIsApplicationNotAckOnly = false;
        Require(manager.ConfirmSuccessorApplied(attached.record->handoffId, attached.record->recordVersion,
            context, 1600).resultKind == handoff::ResultKind::Refused,
            "an ACK-only claim does not satisfy context application");
        context.evidenceIsApplicationNotAckOnly = true;
        auto const applied = manager.ConfirmSuccessorApplied(
            attached.record->handoffId, attached.record->recordVersion, context, 1700);
        Require(applied.resultKind == handoff::ResultKind::Committed &&
            applied.record->state == handoff::HandoffState::ReadyToRelease,
            "verified application evidence is accepted");

        // Deadline expiry blocks instead of releasing the hold.
        auto const expired = manager.EnforceDeadline(applied.record->handoffId, 3500);
        Require(expired.resultKind == handoff::ResultKind::Refused &&
            expired.record->state == handoff::HandoffState::Blocked,
            "an expired handoff is blocked, not completed");
        Require(expired.record->holdActive && dag.HasSchedulingHold(task.projectId, policy::CliId::ClaudeCode),
            "the hold survives deadline expiry");

        handoff::ResumeHandoffCommand resume;
        resume.projectOpen = true;
        resume.startPermissionActive = true;
        resume.sourceFenceStillValid = true;
        resume.priorSuccessorFailed = true;
        resume.priorSuccessorRetiredAndFenced = true;
        resume.newDeadlineActiveMs = 100000;
        auto const resumed = manager.ResumeSessionHandoff(
            expired.record->handoffId, expired.record->recordVersion, resume, 4000);
        Require(resumed.resultKind == handoff::ResultKind::Committed &&
            resumed.record->state == handoff::HandoffState::AwaitingSuccessor,
            "resume returns to the earliest unproved phase");

        successor.successorSessionId = "p6-successor-2";
        auto const attached2 = manager.AttachSuccessor(
            resumed.record->handoffId, resumed.record->recordVersion, successor, 4100);
        Require(attached2.resultKind == handoff::ResultKind::Committed, "the replacement successor attaches");
        context.successorSessionId = "p6-successor-2";
        auto const applied2 = manager.ConfirmSuccessorApplied(
            attached2.record->handoffId, attached2.record->recordVersion, context, 4200);
        Require(applied2.resultKind == handoff::ResultKind::Committed, "its application is confirmed");

        handoff::HandoffCompletionRecheck recheck;
        recheck.sourceStillFencedAndRetired = true;
        recheck.hasUnresolvedUnknownEffects = true;
        recheck.successorStillHealthy = true;
        recheck.projectOpen = true;
        recheck.startPermissionActive = true;
        recheck.currentEpoch = 4;
        recheck.currentGraphRevision = 2;
        recheck.currentSnapshotDigest = task.snapshotDigest;
        recheck.barrierStillSatisfied = true;
        auto const blocked = manager.CompleteSessionHandoff(
            applied2.record->handoffId, applied2.record->recordVersion, recheck, dag, 4300);
        Require(blocked.resultKind == handoff::ResultKind::Refused &&
            blocked.record->state == handoff::HandoffState::Blocked,
            "unresolved effects block completion");
        Require(blocked.record->holdActive && dag.HasSchedulingHold(task.projectId, policy::CliId::ClaudeCode),
            "the hold survives a blocked completion");

        // A blocked handoff is not completed by retrying the same command: it is
        // resumed to the earliest unproved phase and re-proved. The barrier proof
        // is reported no longer valid here, so the earliest unproved phase is
        // synchronization and the application must be confirmed again.
        handoff::ResumeHandoffCommand resume2;
        resume2.projectOpen = true;
        resume2.startPermissionActive = true;
        resume2.sourceFenceStillValid = true;
        resume2.successorStillValid = true;
        resume2.contextAndBarrierStillApplied = false;
        resume2.newDeadlineActiveMs = 200000;
        auto const resumed2 = manager.ResumeSessionHandoff(
            blocked.record->handoffId, blocked.record->recordVersion, resume2, 4400);
        Require(resumed2.resultKind == handoff::ResultKind::Committed &&
            resumed2.record->state == handoff::HandoffState::Synchronizing,
            "resume re-enters the earliest unproved phase instead of completing directly");
        auto const applied3 = manager.ConfirmSuccessorApplied(
            resumed2.record->handoffId, resumed2.record->recordVersion, context, 4500);
        Require(applied3.resultKind == handoff::ResultKind::Committed, "the successor application re-proves");

        recheck.hasUnresolvedUnknownEffects = false;
        auto const completed = manager.CompleteSessionHandoff(
            applied3.record->handoffId, applied3.record->recordVersion, recheck, dag, 4600);
        Require(completed.resultKind == handoff::ResultKind::Committed &&
            completed.record->state == handoff::HandoffState::Completed,
            "completion commits once every recheck is proved");
        Require(!completed.record->holdActive &&
            !dag.HasSchedulingHold(task.projectId, policy::CliId::ClaudeCode),
            "completion releases exactly this hold");

        admission.sessionId = "p6-successor-2";
        admission.nowActiveMs = 4700;
        auto const newLease = dag.RequestAndGrantLease(task.taskId, admission);
        Require(newLease.ok && newLease.lease.has_value(), "the successor receives a fresh lease");
        Require(newLease.lease->leaseId != sourceLease.lease->leaseId &&
            newLease.lease->fencingVersion > sourceLease.lease->fencingVersion,
            "the successor lease is new and fenced above the source, never transferred");
    }

    // ----------------------------------------------------------------------
    // S-1: SEEDED unresolved state (not produced by a live run here).
    // No CLI process launched; mock_cli is only pinned for ExplicitStart.
    // ----------------------------------------------------------------------
    void TestS1_SeededUnresolvedStateReconciliation()
    {
        std::cout << "[S-1] SEEDED unresolved state: restart reconciliation of sessions and turns "
                     "(no CLI launched)...\n";
        TempEnv env("s1");
        std::string projectId;
        std::string turnId;
        {
            Storage storage(env.dbPath);
            projectId = storage.BindProject(Uuid("s1.project"), "S1 Seeded",
                WideToUtf8(env.projectDir.wstring()));
            auto const contribution = SaveUserContribution(storage, projectId, "Seeded in-flight question.");
            auto const turn = storage.AllocateChatTurn(projectId, contribution.submissionId,
                contribution.submissionId, static_cast<std::uint64_t>(storage.Project(projectId)->version),
                "seeded-context-digest");
            turnId = turn.turnId;
            storage.UpdateChatTurnState(turnId, "COLLECTING_RESPONSES");

            // Seeded directly: a crash would leave exactly these non-terminal rows.
            char const* const seededStates[] = { "BUSY", "IDLE", "STARTING" };
            for (int i = 0; i < gateway::kCliCount; ++i)
            {
                AgentSessionRecord session;
                session.sessionId = NewUuid();
                session.projectId = projectId;
                session.cliKey = gateway::CliKey(static_cast<gateway::Cli>(i));
                session.state = seededStates[i];
                session.workspaceRoot = WideToUtf8(env.projectDir.wstring());
                storage.UpsertAgentSession(session);
            }
        }

        {
            Storage storage(env.dbPath);
            TurnOrchestrator orch(storage);
            auto const reconciled = orch.ReconcileOnLaunch();
            Require(reconciled == 3, "every seeded non-terminal session is reconciled");

            auto const sessions = storage.LoadAgentSessions(projectId);
            Require(sessions.size() == 3, "three seeded sessions remain, one per CLI");
            for (auto const& session : sessions)
            {
                if (session.cliKey == gateway::CliKey(gateway::Cli::Hermes))
                    Require(session.state == "UNKNOWN",
                        "a session interrupted mid-operation becomes UNKNOWN, not FAILED");
                else
                    Require(session.state == "STOPPED",
                        "an idle or starting session from a previous run becomes STOPPED");
            }

            auto const turns = storage.LoadChatTurns(projectId);
            Require(turns.size() == 1 && turns[0].turnId == turnId, "the seeded turn is the only turn");
            Require(turns[0].state == "STOPPED", "an in-flight turn is stopped, never finalized by restart");
            Require(!turns[0].failureReason.empty(), "the stop records a precise reason");
            Require(storage.LoadConsolidatedReplies(projectId).empty(), "restart fabricates no reply");

            Require(orch.EvaluateSwitchObservation(projectId) == SwitchObservation::Unknown,
                "an UNKNOWN session makes switch isolation unknown, so a switch is not admitted");

            auto const detections = PinAndDetectMockClis(storage, env.mockCliExe);
            // C08 #2: an unresolved previous outcome blocks Start until an owning
            // reconciliation settles it. The refusal must grant no permission.
            auto const refusedStart = orch.ExplicitStart(projectId, detections);
            Require(!refusedStart.ok,
                "Start is refused while a session's prior outcome is unresolved");
            Require(refusedStart.failureReasonEn.find("Reconcile") != std::string::npos,
                "the refusal tells the user to reconcile the recorded outcome");
            Require(!orch.IsProjectStarted(projectId), "a refused Start grants no permission");

            // The owning reconciliation settles the row once cessation is proven.
            for (auto session : storage.LoadAgentSessions(projectId))
            {
                if (session.state != "UNKNOWN") continue;
                session.state = "STOPPED";
                session.lastError = "Reconciled by the owning test after proving cessation.";
                storage.UpsertAgentSession(session);
            }
            Require(orch.ExplicitStart(projectId, detections).ok,
                "fresh explicit Start succeeds after reconciliation");
            auto const afterStart = storage.LoadAgentSessions(projectId);
            Require(afterStart.size() == 3,
                "Start replaces rows by (project, CLI) instead of adding a second set");
            for (auto const& session : afterStart)
            {
                Require(!session.stopHold, "Start clears the stop hold for the new run");
                // Admission is not a launch: after a restart every session is
                // re-admitted, so the only honest state is STARTING. Checking
                // only the stop hold would accept a row wrongly presented as
                // running (IDLE) or as a failed one (FAILED).
                Require(session.state == "STARTING",
                    "Start records the admitted-but-not-launched state; IDLE requires an observed launch");
                Require(session.lastError == gateway::kAdmittedNotLaunchedReason,
                    "the admitted session carries the registered English reason");
            }
            Require(storage.LoadChatTurns(projectId)[0].state == "STOPPED",
                "Start does not rewrite the stopped turn's history");

            auto const next = SaveUserContribution(storage, projectId, "Question after restart.");
            auto const outcome = orch.ExecuteTurn(projectId, next, detections);
            Require(outcome.completed && outcome.reply.has_value(),
                "the recovered project runs a new turn normally");
        }
    }

    // ----------------------------------------------------------------------
    // U-1: unknown outcome -> quarantine -> restart -> exact negative -> retry.
    // No CLI.
    // ----------------------------------------------------------------------
    void TestU1_UnknownOutcomeQuarantineAndRecovery()
    {
        std::cout << "[U-1] Unknown outcome: quarantine, restart, exact-negative reconciliation, safe retry (no CLI)...\n";
        TempEnv env("u1");
        std::string const projectId = Uuid("u1.project");
        std::string const submission = Uuid("u1.submission");
        std::string const body = "The draft that must survive an unknown outcome.";
        std::string const tamperedBody = "A different body under the same identity.";

        {
            Storage storage(env.dbPath);
            Require(storage.BindProject(projectId, "U1 Unknown", WideToUtf8(env.projectDir.wstring())) == projectId,
                "BindProject returns the project identity");
            Require(storage.StageSubmission(projectId, submission, body) == submission,
                "the submission is staged with its identity");

            // Inject a rollback failure on a refused save: the transaction cannot be
            // proved closed, so the outcome is UNKNOWN and the store is quarantined.
            storage.SetForceRollbackFailureForTesting(true);
            SaveContributionDetail detail;
            auto const disposition = storage.SaveContribution(projectId, submission, tamperedBody, {}, detail);
            Require(disposition == SaveDisposition::Unknown, "an unprovable rollback is an UNKNOWN outcome");
            Require(!detail.rollbackConfirmed && !detail.connectionUsable,
                "the detail does not claim a rollback it could not prove");
            Require(detail.reasonEn.find("UNKNOWN") != std::string::npos,
                "the reason states that the physical outcome is unknown");
            Require(storage.IsQuarantinedForTesting(), "the store is quarantined");

            // Reads stay available so the unresolved state can be described.
            Require(storage.Pending(projectId).has_value(), "the unresolved submission is still readable");
            bool writeRefusedNamingQuarantine = false;
            try { storage.SaveDraft(projectId, "must not be written"); }
            catch (std::exception const& e)
            {
                writeRefusedNamingQuarantine = std::string(e.what()).find("quarantined") != std::string::npos;
            }
            Require(writeRefusedNamingQuarantine,
                "a write is refused by admission and the refusal names the quarantine");
        }

        {
            // Reopening is the authorized recovery: the unknown transaction died
            // with its connection.
            Storage storage(env.dbPath);
            Require(!storage.IsQuarantinedForTesting(), "reopening clears the quarantine");
            auto const pending = storage.Pending(projectId);
            Require(pending.has_value() && pending->id == submission && pending->body == body,
                "the same submission identity and the full original draft are preserved");
            Require(!storage.RowIdForSubmission(projectId, submission).has_value(),
                "exact negative: no contribution was committed for that identity");
            ContributionsQuery query;
            query.projectId = projectId;
            query.limit = 50;
            Require(storage.ContributionsPaged(query).items.empty(),
                "nothing from the unknown attempt is visible as a contribution");

            // The retry uses the reconciled identity and text.
            SaveContributionDetail retryDetail;
            auto const retried = storage.SaveContribution(projectId, submission, body, {}, retryDetail);
            Require(retried == SaveDisposition::Saved, "the reconciled retry commits");
            Require(!storage.Pending(projectId).has_value(), "the pending row is retired by the confirmed commit");
            auto const page = storage.ContributionsPaged(query);
            Require(page.items.size() == 1 && page.items[0].submissionId == submission &&
                page.items[0].body == body, "exactly one contribution exists, with the original text");
            for (auto const& item : page.items)
                Require(item.body != tamperedBody, "the unadopted body is nowhere in the store");
        }
    }

    // ----------------------------------------------------------------------
    // P-7: control-only contribution creates no turn and consumes no ordinal.
    // No CLI.
    // ----------------------------------------------------------------------
    void TestP7_ControlOnlyCreatesNoTurn()
    {
        std::cout << "[P-7] Control-only contribution: no turn, no writer ordinal (no CLI)...\n";
        TempEnv env("p7");
        Storage storage(env.dbPath);
        std::string const projectId = storage.BindProject(
            Uuid("p7.project"), "P7 Control", WideToUtf8(env.projectDir.wstring()));

        Require(ParseControlDirective("  /STOP ") == ControlDirective::Stop,
            "alias recognition is trimmed and case-insensitive");
        Require(!IsControlOnlyContribution("Please stop the build"),
            "mixed text is never control-only");

        auto const control = SaveUserContribution(storage, projectId, "/stop");
        Require(IsControlOnlyContribution(control),
            "the persisted control record is classified as control-only");

        TurnOrchestrator orch(storage);
        Require(!orch.TryAllocateTurnForContribution(projectId, control).has_value(),
            "a control-only message allocates no turn");
        std::array<std::optional<gateway::Detection>, gateway::kCliCount> noDetections{};
        auto const controlOutcome = orch.ExecuteTurn(projectId, control, noDetections);
        Require(controlOutcome.isControlOnly && !controlOutcome.completed,
            "the control executes immediately and creates no conversational turn");
        Require(storage.LoadChatTurns(projectId).empty(), "no chat_turns row exists");

        auto const next = SaveUserContribution(storage, projectId, "First real question.");
        Require(orch.EnsureTurnAllocated(projectId, next).turnOrdinal == 0,
            "the control consumed no writer ordinal");
    }

    // ----------------------------------------------------------------------
    // D-1: the control-only flag survives a durable round trip.
    //
    // Storage.h declares SaveContribution(..., SaveContributionDetail&,
    // bool isControlOnly). It is now defined, ContributionsPaged and
    // ContributionsWindow project is_control_only back onto Contribution, and
    // this group proves the round trip through the ordinary read path. The
    // caller that decides a message is control-only still lives in the window
    // (another owner's file); this group proves the Storage contract only.
    // ----------------------------------------------------------------------
    void TestD1_ControlOnlyFlagRoundTrips()
    {
        std::cout << "[D-1] Control-only flag survives a durable round trip (no CLI)...\n";
        TempEnv env("d1");
        Storage storage(env.dbPath);
        std::string const projectId = storage.BindProject(
            Uuid("d1.project"), "D1 Project", WideToUtf8(env.projectDir.wstring()));

        auto readBack = [&](std::string const& submissionId) {
            ContributionsQuery q;
            q.projectId = projectId;
            q.limit = 50;
            std::optional<Contribution> found;
            for (auto const& item : storage.ContributionsPaged(q).items)
                if (item.submissionId == submissionId) found = item;
            return found;
        };

        std::string const controlBody = "/start";
        std::string const controlId = storage.StageSubmission(projectId, NewUuid(), controlBody);
        SaveContributionDetail controlDetail;
        Require(storage.SaveContribution(projectId, controlId, controlBody, {}, controlDetail, true) ==
                SaveDisposition::Saved,
            "the control-only contribution is saved: " + controlDetail.reasonEn);
        auto const control = readBack(controlId);
        Require(control.has_value(), "the control-only contribution is read back");
        Require(control->isControlOnly, "the control-only flag is projected on read");

        auto const ordinary = SaveUserContribution(storage, projectId, "An ordinary message.");
        Require(!ordinary.isControlOnly, "an ordinary contribution is not marked control-only");
    }

    // ----------------------------------------------------------------------
    // W-3: Wave 2 Application Wiring (CB-02, CB-03, CB-04, CB-05, CB-06,
    //      CB-11, CB-12, CB-14).
    // ----------------------------------------------------------------------
    void TestW3_Wave2ContractWiring()
    {
        std::cout << "[W-3] Verifying Wave 2 application wiring (CB-02..CB-06, CB-11, CB-12, CB-14)...\n";
        TempEnv env("w3");

        // Write a sample file in projectDir for RepositoryManifest (CB-12).
        {
            std::ofstream ofs(env.projectDir / "notes.md", std::ios::binary);
            ofs << "# Sample Project Notes\nAll content is English-only.\n";
        }

        std::string projectId;
        std::string handoffId;
        std::string execIntentId;
        std::string taskId = NewUuid();
        std::string attemptId = NewUuid();

        {
            Storage storage(env.dbPath);
            projectId = storage.BindProject(NewUuid(), "Wave 2 Project", WideToUtf8(env.projectDir.wstring()));
            storage.SetProjectApprovedEpoch(projectId, 2);
            auto const detections = PinAndDetectMockClis(storage, env.mockCliExe);

            // CB-06 & CB-11: TurnOrchestrator uses approvedEpoch (not version) and
            // transitions ProjectLifecyclePhase cleanly on Start/Pause/Resume/Stop.
            int const versionBeforeStart = storage.Project(projectId)->version;
            TurnOrchestrator orch(storage);
            auto const startRes = orch.ExplicitStart(projectId, detections);
            Require(startRes.ok, "ExplicitStart must succeed");
            auto projAfterStart = storage.Project(projectId);
            Require(projAfterStart && projAfterStart->lifecyclePhase == ProjectLifecyclePhase::OPEN_ACTIVE,
                "ExplicitStart transitions lifecycle to OPEN_ACTIVE");
            Require(projAfterStart->version > versionBeforeStart,
                "Project version incremented on lifecycle transition while approvedEpoch remained 2");
            for (auto const& s : startRes.sessions)
            {
                Require(s.approvedEpoch == 2, "AgentSessionRecord must use approvedEpoch (2), not project.version");
            }
            auto const contrib = SaveUserContribution(storage, projectId, "Check Wave 2 epoch consistency.");
            auto const turn = orch.EnsureTurnAllocated(projectId, contrib);
            Require(turn.approvedEpoch == 2, "ChatTurnRecord must use approvedEpoch (2)");

            auto const pauseRes = orch.ExplicitPause(projectId);
            Require(pauseRes.ok, "ExplicitPause must succeed");
            Require(storage.Project(projectId)->lifecyclePhase == ProjectLifecyclePhase::PAUSED,
                "ExplicitPause transitions lifecycle to PAUSED");

            auto const resumeRes = orch.ExplicitResume(projectId, detections);
            Require(resumeRes.ok, "ExplicitResume must succeed");
            Require(storage.Project(projectId)->lifecyclePhase == ProjectLifecyclePhase::OPEN_ACTIVE,
                "ExplicitResume transitions lifecycle to OPEN_ACTIVE");

            // CB-02: Single lease admission path via Storage::AdmitSingleLeaseForAttempt.
            TaskRecord tRow;
            tRow.taskId = taskId;
            tRow.projectId = projectId;
            tRow.workRequestId = NewUuid();
            tRow.approvedEpoch = 2;
            tRow.graphRevision = 1;
            tRow.snapshotDigest = Sha256Hex("snap").value_or(std::string(64, 'b'));
            tRow.assignedCli = "hermes";
            tRow.state = "READY";
            tRow.minimumValidFencingVersion = 1;
            tRow.createdAtUtc = decisions::UtcTimestampNow();
            tRow.updatedAtUtc = tRow.createdAtUtc;
            storage.UpsertTask(tRow);

            std::string const scopeKey = Storage::TaskFencingScopeKey(projectId, taskId);
            std::uint64_t const fence1 = storage.AllocateFencingVersion(scopeKey, projectId, taskId);
            LeaseRecord l1;
            l1.leaseId = NewUuid();
            l1.projectId = projectId;
            l1.taskId = taskId;
            l1.attemptId = attemptId;
            l1.cliKey = "hermes";
            l1.sessionId = startRes.sessions[0].sessionId;
            l1.approvedEpoch = 2;
            l1.fencingVersion = fence1;
            l1.state = "ACTIVE";
            l1.createdAtUtc = decisions::UtcTimestampNow();
            l1.updatedAtUtc = l1.createdAtUtc;
            std::string leaseErr;
            Require(storage.AdmitSingleLeaseForAttempt(l1, &leaseErr), "First lease admission must succeed");

            LeaseRecord lDup = l1;
            lDup.leaseId = NewUuid();
            lDup.fencingVersion = fence1 + 1;
            Require(!storage.AdmitSingleLeaseForAttempt(lDup, &leaseErr),
                "Second active lease for same (task_id, attempt_id) must be rejected");

            LeaseRecord lStale = l1;
            lStale.leaseId = NewUuid();
            lStale.attemptId = NewUuid();
            lStale.fencingVersion = 0; // stale
            Require(!storage.AdmitSingleLeaseForAttempt(lStale, &leaseErr),
                "Stale fencingVersion lease must be rejected");

            // CB-04: Durable execution intent + launched telemetry, left LAUNCHED to test crash recovery.
            execIntentId = NewUuid();
            ExecutionStorageRecord ex;
            ex.executionId = execIntentId;
            ex.projectId = projectId;
            ex.taskId = taskId;
            ex.attemptId = attemptId;
            ex.leaseId = l1.leaseId;
            ex.fencingVersion = fence1;
            ex.cliKey = "hermes";
            ex.operationProfile = "WorkspaceWrite";
            ex.confinementMode = "RestrictedLowIntegrity";
            ex.intentDigest = Sha256Hex("intent-" + execIntentId).value_or(std::string(64, 'a'));
            ex.state = "INTENDED";
            ex.startedAtUtc = decisions::UtcTimestampNow();
            storage.RecordExecutionIntent(ex);
            storage.MarkExecutionLaunched(execIntentId, 4242, 0x1000, true, false);

            // CB-03: Begin Handoff #9 through WorkflowCoordinator and verify durability.
            WorkflowCoordinator coord(storage, orch);
            handoff::BeginHandoffCommand hCmd;
            hCmd.idempotencyKey = "w3-handoff-idem-" + NewUuid();
            hCmd.projectId = projectId;
            hCmd.cliId = policy::CliId::KiloCode;
            hCmd.sourceSessionId = startRes.sessions[1].sessionId;
            hCmd.approvedEpoch = 2;
            hCmd.graphRevision = 1;
            hCmd.snapshotDigest = Sha256Hex("snap").value_or(std::string(64, 'b'));
            hCmd.affectedOperationIds = { taskId };
            hCmd.projectOpen = true;
            hCmd.startPermissionActive = true;
            hCmd.nowActiveMs = 1000;
            hCmd.timeoutMs = 600000;
            auto const hBegun = coord.BeginSessionHandoff(hCmd);
            Require(hBegun.resultKind == handoff::ResultKind::Committed && hBegun.record.has_value(),
                "WorkflowCoordinator::BeginSessionHandoff must commit");
            handoffId = hBegun.record->handoffId;
            Require(coord.HasActiveHandoffHold(projectId, policy::CliId::KiloCode),
                "Active scheduling hold must be set");
            Require(!storage.LoadActiveSchedulingHolds(projectId).empty(),
                "Scheduling hold must be durable in SQLite");

            auto const stopRes = orch.ExplicitStop(projectId);
            Require(stopRes.ok, "ExplicitStop must succeed");
            Require(storage.Project(projectId)->lifecyclePhase == ProjectLifecyclePhase::OPEN_IDLE,
                "ExplicitStop transitions lifecycle to OPEN_IDLE");
        }

        // Reopen Storage + WorkflowCoordinator to verify CB-03 and CB-04 restart reconciliation.
        {
            Storage storage2(env.dbPath);
            TurnOrchestrator orch2(storage2);
            WorkflowCoordinator coord2(storage2, orch2);
            std::size_t const recCount = coord2.ReconcileOnLaunch();
            Require(recCount >= 1, "ReconcileOnLaunch must reconcile interrupted state");

            // CB-04: Interrupted execution reconciled to UNKNOWN with preserved telemetry.
            auto const exAfter = storage2.GetExecutionRecord(execIntentId);
            Require(exAfter.has_value() && exAfter->state == "UNKNOWN",
                "Interrupted LAUNCHED execution must reconcile to UNKNOWN");
            Require(exAfter->processId == 4242 && exAfter->isRestrictedToken && exAfter->effectiveIntegrityRid == 0x1000,
                "Execution telemetry must be preserved across restart");

            // CB-03: Handoff #9 and its scheduling hold restored across restart, then completed.
            auto const hRestored = coord2.GetSessionHandoff(handoffId);
            Require(hRestored.has_value() && hRestored->state == handoff::HandoffState::FencingSource,
                "Nonterminal handoff must be restored after restart");
            Require(coord2.HasActiveHandoffHold(projectId, policy::CliId::KiloCode),
                "Active scheduling hold must survive restart");

            handoff::SourceFenceProof fenceProof;
            fenceProof.allAffectedLeasesFenced = true;
            fenceProof.gatewaySourceRetired = true;
            fenceProof.attributableEffectsCeasedOrRevoked = true;
            fenceProof.hasUnresolvedUnknownOutcome = false;
            auto const fenced = coord2.ConfirmHandoffSourceFenced(
                handoffId, hRestored->recordVersion, fenceProof, 1200);
            Require(fenced.resultKind == handoff::ResultKind::Committed, "ConfirmHandoffSourceFenced must commit");

            handoff::SuccessorAttachmentProof succProof;
            succProof.successorSessionId = NewUuid();
            succProof.projectId = projectId;
            succProof.cliId = policy::CliId::KiloCode;
            succProof.nativeProbePassed = true;
            succProof.sessionHealthy = true;
            succProof.sourceFenceVerified = true;
            succProof.projectOpen = true;
            succProof.startPermissionActive = true;
            auto const attached = coord2.AttachHandoffSuccessor(
                handoffId, fenced.record->recordVersion, succProof, 1300);
            Require(attached.resultKind == handoff::ResultKind::Committed, "AttachHandoffSuccessor must commit");

            handoff::SuccessorContextProof ctxProof;
            ctxProof.successorSessionId = succProof.successorSessionId;
            ctxProof.appliedEpoch = 2;
            ctxProof.appliedGraphRevision = 1;
            ctxProof.appliedSnapshotDigest = hRestored->snapshotDigest;
            ctxProof.planApplied = true;
            ctxProof.affectedAllThreeBarrierSatisfied = true;
            ctxProof.evidenceIsApplicationNotAckOnly = true;
            auto const applied = coord2.ConfirmHandoffSuccessorApplied(
                handoffId, attached.record->recordVersion, ctxProof, 1400);
            Require(applied.resultKind == handoff::ResultKind::Committed, "ConfirmHandoffSuccessorApplied must commit");

            handoff::HandoffCompletionRecheck recheck;
            recheck.sourceStillFencedAndRetired = true;
            recheck.hasUnresolvedUnknownEffects = false;
            recheck.successorStillHealthy = true;
            recheck.projectOpen = true;
            recheck.startPermissionActive = true;
            recheck.currentEpoch = 2;
            recheck.currentGraphRevision = 1;
            recheck.currentSnapshotDigest = hRestored->snapshotDigest;
            recheck.barrierStillSatisfied = true;
            auto const completed = coord2.CompleteSessionHandoff(
                handoffId, applied.record->recordVersion, recheck, 1500);
            Require(completed.resultKind == handoff::ResultKind::Committed &&
                completed.record->state == handoff::HandoffState::Completed,
                "CompleteSessionHandoff must commit");
            Require(!coord2.HasActiveHandoffHold(projectId, policy::CliId::KiloCode) &&
                storage2.LoadActiveSchedulingHolds(projectId).empty(),
                "CompleteSessionHandoff must release the durable scheduling hold");
        }

        // CB-05: Bounded repair loop persists attempts and stops on repeated identical signature (limit=3).
        {
            Storage storage3(env.dbPath);
            fs::path const badStaging = env.root / "bad_staging";
            fs::create_directories(badStaging);
            {
                std::ofstream ofs(badStaging / "bad.md", std::ios::binary);
                ofs << "This has forbidden non-Latin text: \xC3\xA9.\n";
            }
            evidence::CollectionRequest colReq;
            colReq.projectId = projectId;
            colReq.taskId = taskId;
            colReq.attemptId = attemptId;
            colReq.fencingVersion = 1;
            colReq.workspaceRoot = badStaging;
            colReq.relativePaths = { "bad.md" };

            validation::ValidationCriterion c;
            c.criterionId = "crit-english";
            c.requirementId = "req-w3";
            c.descriptionEn = "English-only prose check";
            c.oracleClass = validation::OracleClass::EnglishProseOnly;
            c.applicableWorkKind = validation::WorkKind::DocumentReport;
            c.blocking = true;
            c.targetRelativePaths = { "bad.md" };
            validation::DocumentOracleSpec ds;
            ds.requireNonEmpty = true;
            ds.requireEnglishOnly = true;
            c.documentSpec = ds;

            validation::RepairPolicy policy;
            policy.maxRepairAttempts = 5;
            policy.stopOnRepeatedSignature = true;
            policy.maxIdenticalSignatures = 3;

            auto propose = [](validation::FailureDiagnostic const& diag,
                              std::size_t attemptNum,
                              std::vector<validation::RepairAttemptRecord> const&) -> validation::RepairProposalResult
            {
                validation::RepairProposalResult r;
                r.proposed = true;
                r.hypothesis.hypothesisId = "hyp-" + std::to_string(attemptNum);
                r.hypothesis.summaryEn = "Attempt repair for " + diag.criterionId;
                r.hypothesis.expectedEffectEn = "English check passes";
                r.hypothesis.targetRelativePaths = { "bad.md" };
                r.applyEdits = [](std::filesystem::path const&, std::string&) { return true; }; // leaves bad.md unchanged
                return r;
            };
            auto persist = [&](validation::RepairAttemptRecord const& rec, std::string&) -> bool
            {
                RepairAttemptStorageRecord row;
                row.repairId = "rep-" + NewUuid();
                row.projectId = projectId;
                row.taskId = taskId;
                row.attemptId = attemptId;
                row.attemptNumber = rec.attemptNumber;
                row.state = validation::RepairStateText(rec.state);
                row.failureSignature = rec.failureSignature;
                row.payloadJson = "{}";
                row.createdAtUtc = decisions::UtcTimestampNow();
                storage3.SaveRepairAttempt(row);
                return true;
            };
            auto const repRes = validation::ValidationRepairEngine::RunBoundedRepairLoop(
                colReq, validation::WorkKind::DocumentReport, { c }, policy, propose, {}, persist);
            Require(!repRes.succeeded(), "Unchanged failing artifact must not succeed");
            Require(repRes.attemptsExecuted <= 3, "Repair loop must stop by 3 identical signatures");
            Require(storage3.LoadRepairAttempts(projectId, taskId).size() == repRes.attemptsExecuted,
                "Every repair attempt must be persisted to SQLite");
        }

        // CB-12: RepositoryManifest builds deterministically and freezes identical assignments for all 3 CLIs.
        {
            auto const man = manifest::RepositoryManifestBuilder::Build(projectId, 2, env.projectDir);
            Require(man.rootValid && !man.manifestDigest.empty() && man.entries.size() == 1,
                "RepositoryManifest must inventory notes.md");
            std::string reason;
            auto const cov = manifest::RepositoryManifestBuilder::RecomputeCoverage(man, reason);
            Require(cov == manifest::ManifestCoverageStatus::Complete,
                "RecomputeCoverage must verify Complete coverage");
            auto const frozen = manifest::RepositoryManifestBuilder::FreezeAllThreeAssignments(man);
            Require(frozen.size() == 3 &&
                frozen[0].manifestDigest == man.manifestDigest &&
                frozen[1].manifestDigest == man.manifestDigest &&
                frozen[2].manifestDigest == man.manifestDigest,
                "All 3 CLIs must receive identical frozen manifestDigest");
        }

        // CB-14: RuntimeSchemaValidator rejects unknown extra keys fail-closed.
        {
            std::string const badJson = "{\"contract_version\":\"1.0.0\",\"unknown_key\":1}";
            Require(!schema::RuntimeSchemaValidator::ValidateWorkRequest(badJson).ok(),
                "RuntimeSchemaValidator must reject invalid WorkRequest");
            Require(!schema::RuntimeSchemaValidator::ValidateTaskContract(badJson).ok(),
                "RuntimeSchemaValidator must reject invalid TaskContract");
            Require(!schema::RuntimeSchemaValidator::ValidateValidationVerdict(badJson).ok(),
                "RuntimeSchemaValidator must reject invalid ValidationVerdict");
            Require(!schema::RuntimeSchemaValidator::ValidateDeliverySummary(badJson).ok(),
                "RuntimeSchemaValidator must reject invalid DeliverySummary");
        }

        std::cout << "[W-3] PASSED\n";
    }
}

int main()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    int failures = 0;
    auto run = [&failures](char const* name, void (*test)())
    {
        try
        {
            test();
        }
        catch (std::exception const& e)
        {
            std::cerr << "[" << name << "] FAILED: " << e.what() << "\n";
            ++failures;
        }
        catch (...)
        {
            std::cerr << "[" << name << "] FAILED: unknown exception\n";
            ++failures;
        }
    };

    // Run modes: W-1, W-2, P-2, P-3, P-4 and P-5 (turn half) use the controlled
    // CLI mock_cli.exe; P-1, P-5 (storage half), P-6, P-7, S-1, U-1 and D-1 use
    // no CLI. NO real CLI runs in this file.
    run("W-1", TestW1_EndToEndRequestToDelivery);
    run("W-2", TestW2_MidWorkInterruptAndRestartRecovery);
    run("P-1", TestP1_CommandReceiptAndOutboxDelivery);
    run("P-2", TestP2_PostCommitReceiptLossReconciliation);
    run("P-3", TestP3_ResponseDraftReviewAndReplyPersistence);
    run("P-4", TestP4_StopInterruptionAndRestart);
    run("P-5", TestP5_ProjectSwitchingIsolation);
    run("P-6", TestP6_SessionReplacementHandoff);
    run("P-7", TestP7_ControlOnlyCreatesNoTurn);
    run("S-1", TestS1_SeededUnresolvedStateReconciliation);
    run("U-1", TestU1_UnknownOutcomeQuarantineAndRecovery);
    run("D-1", TestD1_ControlOnlyFlagRoundTrips);
    run("W-3", TestW3_Wave2ContractWiring);

    CoUninitialize();
    if (failures == 0)
    {
        std::cout << "All workflow_integration_tests PASSED." << std::endl;
        return 0;
    }
    std::cout << "workflow_integration_tests: " << failures << " test group(s) FAILED." << std::endl;
    return 1;
}
