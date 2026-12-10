#pragma once
// Layer 2 Orchestrator: End-to-end Workflow Coordinator (pch-free, WinUI-independent).
//
// Connects all layers:
// - PlanSyncService (6-step engineering request & all-three synchronization barrier #8)
// - CouncilEngine (FULL 3-agent council round)
// - RequirementDecisionService (requirements, HARD_LOCK decisions, WorkRequest)
// - TaskDagEngine + HandoffManager + WorkspaceManager + PolicyEngine
// - EvidenceEngine + ValidationRepairEngine + PublicationJournal + Storage (Schema v7)
//
// Invariants enforced:
// - Explicit Start is required per project and per application run.
// - No direct canonical root writes by agents: execution runs in isolated
//   WorkspaceManager staging directories under ExecutionKernel OS confinement.
// - All 3 CLIs participate in Intake, Council, and Plan Synchronization Barrier (#8).
// - Mid-work restart / crash recovery reconciles interrupted tasks, leases,
//   fencing watermarks, and publication journals fail-closed.

#include "AgentGateway.h"
#include "CliAdapters.h"
#include "CouncilEngine.h"
#include "EvidenceEngine.h"
#include "HandoffManager.h"
#include "PlanSyncService.h"
#include "PolicyEngine.h"
#include "PublicationJournal.h"
#include "RequirementDecisionService.h"
#include "Storage.h"
#include "TaskDagEngine.h"
#include "TurnOrchestrator.h"
#include "ValidationRepairEngine.h"
#include "WorkspaceManager.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace mayasaba::orchestrator
{
    struct WorkflowOutcome
    {
        bool ok{ false };
        bool interrupted{ false };
        bool awaitingQuestions{ false };
        bool awaitingPlanApproval{ false };
        bool delivered{ false };
        std::string workflowId;
        std::string requestId;
        std::string taskId;
        std::string phase;
        std::string messageEn;
        std::string errorEn;
        std::optional<WorkflowRunRecord> run;
        std::optional<DeliverySummaryStorageRecord> deliverySummary;
    };

    class WorkflowCoordinator final
    {
    public:
        WorkflowCoordinator(Storage& storage, TurnOrchestrator& orchestrator);
        ~WorkflowCoordinator();

        WorkflowCoordinator(WorkflowCoordinator const&) = delete;
        WorkflowCoordinator& operator=(WorkflowCoordinator const&) = delete;

        // Reconciles any in-flight workflow runs, active/requested leases,
        // running/verifying tasks, and unreconciled publication journals from a
        // prior crashed/closed run. Must be called at app launch.
        std::size_t ReconcileOnLaunch();

        // Steps 1-4: Initiates EngineeringRequest + RequestContextSnapshot, collects
        // independent 3-CLI intake, checks material questions (stopping at
        // AWAITING_QUESTIONS if any exist), or runs FULL 3-agent CouncilEngine round
        // and stops at AWAITING_PLAN_APPROVAL.
        WorkflowOutcome StartWorkflowFromContribution(
            std::string const& projectId,
            Contribution const& contribution,
            std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections,
            validation::WorkKind workKind = validation::WorkKind::DocumentReport,
            std::chrono::milliseconds perInvocationBudget = std::chrono::milliseconds(90000));

        // Step 3 -> 4: Records explicit user Chat answer to material questions and
        // advances through FULL 3-agent CouncilEngine round to AWAITING_PLAN_APPROVAL.
        WorkflowOutcome ResolveQuestionsFromContribution(
            std::string const& projectId,
            std::string const& workflowId,
            Contribution const& answerContribution,
            std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections,
            std::chrono::milliseconds perInvocationBudget = std::chrono::milliseconds(90000));

        // Steps 5-6 -> Task Execution -> Validation/Repair -> Publication -> Delivery:
        // Persists UserApprovalProof, approves requirements & binds HARD_LOCK decision,
        // executes all-3 PlanSync Barrier #8, runs every authorized plan task in
        // dependency order in staging, validates with task-appropriate oracles,
        // publishes atomically, and emits DeliverySummary.
        WorkflowOutcome ApprovePlanAndExecute(
            std::string const& projectId,
            std::string const& workflowId,
            std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections,
            std::chrono::milliseconds perInvocationBudget = std::chrono::milliseconds(90000));

        // Resumes an interrupted/blocked workflow after explicit Start + Resume Work:
        // validates project & sessions, re-admits a fresh task attempt with a
        // fencingVersion strictly above the bumped watermark, and completes execution,
        // validation, publication, and delivery.
        WorkflowOutcome ResumeWorkflow(
            std::string const& projectId,
            std::string const& workflowId,
            std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections,
            std::chrono::milliseconds perInvocationBudget = std::chrono::milliseconds(90000));

        // Validates a fencingVersion against the durable Storage watermark for a task.
        bool ValidateTaskFencingVersion(
            std::string const& projectId,
            std::string const& taskId,
            std::uint64_t fencingVersion,
            std::string* reasonEn = nullptr) const;

        // Read-only accessors for tests and UI projections.
        std::vector<WorkflowRunRecord> LoadWorkflowRuns(std::string const& projectId, bool activeOnly = false) const;
        std::optional<WorkflowRunRecord> GetWorkflowRun(std::string const& workflowId) const;
        std::optional<plansync::EngineeringRequestRecord> GetEngineeringRequest(std::string const& requestId) const;

    private:
        Storage& storage_;
        TurnOrchestrator& orchestrator_;

        decisions::SqliteRequirementDecisionRepository decisionRepo_;
        decisions::RequirementDecisionService decisionService_;
        council::SqliteCouncilRepository councilRepo_;
        council::CouncilEngine councilEngine_;
        plansync::SqlitePlanSyncRepository planSyncRepo_;
        plansync::PlanSyncService planSyncService_;

        tasks::TaskDagEngine taskEngine_;
        workspace::WorkspaceManager workspaceManager_;
        handoff::HandoffManager handoffManager_;
        mutable std::mutex mutex_;

        WorkflowOutcome RunCouncilToApproval(
            ProjectRecord const& project,
            WorkflowRunRecord& run,
            plansync::EngineeringRequestRecord const& req,
            std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections,
            std::chrono::milliseconds perInvocationBudget);

        WorkflowOutcome ExecuteBarrierAndTask(
            ProjectRecord const& project,
            WorkflowRunRecord& run,
            plansync::EngineeringRequestRecord const& req,
            std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections,
            std::chrono::milliseconds perInvocationBudget);

        // Dependency-gated execution of the authorized plan revision. Every
        // TaskContract of the revision is materialized into a durable
        // TaskRecord before anything runs, the whole revision is registered
        // with the Task/DAG Engine and validated as one graph, and each task is
        // executed only after the Engine reports it eligible (dependencies
        // COMPLETED, no cycle, no conflicting lease). A task whose dependencies
        // are not completed stays WAITING_DEPENDENCY; if nothing is eligible
        // while work remains the run is blocked with a precise reason. One run
        // identity is kept and the outcome reports the last executed task plus
        // an aggregate summary. `planSnapshotDigest` is the synchronized
        // context digest a newly materialized task is bound to.
        WorkflowOutcome ExecutePlanTaskGraph(
            ProjectRecord const& project,
            WorkflowRunRecord& run,
            plansync::EngineeringRequestRecord const& req,
            std::string const& planSnapshotDigest,
            std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections,
            std::chrono::milliseconds perInvocationBudget);

        WorkflowOutcome ExecuteTaskAttemptAndDeliver(
            ProjectRecord const& project,
            WorkflowRunRecord& run,
            plansync::EngineeringRequestRecord const& req,
            TaskRecord& taskRow,
            std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections,
            std::chrono::milliseconds perInvocationBudget);
    };
}
