// Headless end-to-end integration tests for WorkflowCoordinator (W-1 & W-2).
#include "WorkflowCoordinator.h"
#include "NativeIds.h"
#include "Sha256Hex.h"
#include "TaskDependencyProjection.h"

#include <windows.h>

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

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

    void TestW1_EndToEndRequestToDelivery()
    {
        std::cout << "[W-1] Starting complete headless WorkflowCoordinator request-to-delivery test...\n";
        TempEnv env("w1");
        Storage storage(env.dbPath);
        auto const detections = PinAndDetectMockClis(storage, env.mockCliExe);
        auto const project = CreateAndBindProject(storage, env.projectDir, "Workflow W1 Project");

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
}

int main()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    try
    {
        TestW1_EndToEndRequestToDelivery();
        TestW2_MidWorkInterruptAndRestartRecovery();
        CoUninitialize();
        std::cout << "All workflow_integration_tests PASSED." << std::endl;
        return 0;
    }
    catch (std::exception const& e)
    {
        std::cerr << "EXCEPTION: " << e.what() << std::endl;
        CoUninitialize();
        return 1;
    }
    catch (...)
    {
        std::cerr << "UNKNOWN EXCEPTION" << std::endl;
        CoUninitialize();
        return 1;
    }
}
