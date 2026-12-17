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
#include <string_view>
#include <vector>

namespace mayasaba::orchestrator
{
    // The bounds stated in the durable research assignment. They describe what
    // the assignment authorizes and are recorded verbatim, so the record and the
    // run cannot drift apart. Every word must pass the shared English prose gate
    // (mayasaba::IsEnglishAgentProse); council_tests asserts exactly these
    // strings rather than a copy, so a rejected scope fails a test instead of
    // silently blocking research at runtime.
    inline constexpr std::string_view kResearchScopeEn =
        "Read-only native web search and fetch only, without file writes, without a shell, "
        "and without network access beyond the three coding agents.";
    inline constexpr std::string_view kResearchEvidenceRequirementsEn =
        "Each finding must cite the source address it was read from. "
        "A source stays unverified until the controller observes the fetch.";
    inline constexpr std::string_view kResearchBudgetRequirementsEn =
        "Ninety seconds for each of the three coding agents.";

    struct ResearchAssignmentOutcome
    {
        bool ok{ false };
        std::string assignmentId;
        std::string questionId;
        std::string scopeDigest;
        std::string errorEn;
    };

    // Facts a task lease consumes, each derived from an owning record. A
    // default-constructed value establishes nothing and is a refusal.
    //
    // `confinementRequestPermitted` is a PERMIT, not proof of applied
    // confinement. A lease is decided before any process exists, so the only
    // honest confinement question at that point is whether the requested mode
    // is registered and compatible with the action (C08's minimum order puts
    // the lease fence before execution admission). The applied-mode claim is
    // made only after launch, by the kernel's observed token telemetry, which
    // CliAdapters re-checks through ValidateConfinementPolicy and returns as
    // InvocationOutcome::confinementProof. Nothing here may be read as that
    // proof.
    struct TaskLeaseAdmissionFacts
    {
        bool admissible{ false };
        bool contextApplied{ false };
        bool barrierSatisfied{ false };
        bool confinementRequestPermitted{ false };
        std::string refusalEn;
    };

    // Pure derivation used by ExecutePlanTaskGraph. `readinessReady` and
    // `barrierStateSatisfied` come from PlanSyncService's owning-record
    // evaluation (which re-checks the Context Synchronizer barrier), and
    // `confinementDecision` from PolicyEngine's request admissibility check.
    // Any unknown or partial state refuses with the owner's own reason; no
    // input is defaulted to true.
    inline TaskLeaseAdmissionFacts DeriveTaskLeaseAdmission(
        bool readinessReady,
        bool barrierStateSatisfied,
        std::string const& readinessReasonEn,
        policy::PolicyDecision const& confinementDecision)
    {
        TaskLeaseAdmissionFacts facts;
        if (!readinessReady)
        {
            facts.refusalEn = "The plan synchronization barrier is not established: " +
                (readinessReasonEn.empty() ? std::string("readiness is unknown.") : readinessReasonEn);
            return facts;
        }
        if (!barrierStateSatisfied)
        {
            facts.refusalEn =
                "The barrier record is not satisfied or released; dependent task leases are withheld.";
            return facts;
        }
        if (!confinementDecision.allowed)
        {
            facts.refusalEn = "The requested confinement is not admissible for this execution: " +
                confinementDecision.messageEn;
            return facts;
        }
        facts.contextApplied = true;
        facts.barrierSatisfied = true;
        facts.confinementRequestPermitted = true;
        facts.admissible = true;
        return facts;
    }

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

        // Records the durable ResearchAssignment owner record for one research
        // run and returns its identities. The assignment is the authority for
        // the run: the caller dispatches no CLI until this succeeds. A retry for
        // the same project and question resolves to the same assignment through
        // a deterministic idempotency key. When `contextDigest` is empty the
        // bound project's own context identity is derived (project, epoch,
        // canonical folder), because this slice has no frozen context snapshot.
        ResearchAssignmentOutcome AuthorizeResearchAssignment(
            ProjectRecord const& project,
            std::string const& question,
            std::string const& contextDigest);

        // Validates a fencingVersion against the durable Storage watermark for a task.
        bool ValidateTaskFencingVersion(
            std::string const& projectId,
            std::string const& taskId,
            std::uint64_t fencingVersion,
            std::string* reasonEn = nullptr) const;

        // Handoff Machine #9 (CB-03): durable session replacement & scheduling hold.
        // Never transfers a lease or mutates the project epoch.
        handoff::HandoffCommandResult BeginSessionHandoff(
            handoff::BeginHandoffCommand const& cmd);
        handoff::HandoffCommandResult ConfirmHandoffSourceFenced(
            std::string const& handoffId,
            std::uint64_t expectedRecordVersion,
            handoff::SourceFenceProof const& proof,
            std::uint64_t nowActiveMs);
        handoff::HandoffCommandResult AttachHandoffSuccessor(
            std::string const& handoffId,
            std::uint64_t expectedRecordVersion,
            handoff::SuccessorAttachmentProof const& proof,
            std::uint64_t nowActiveMs);
        handoff::HandoffCommandResult ConfirmHandoffSuccessorApplied(
            std::string const& handoffId,
            std::uint64_t expectedRecordVersion,
            handoff::SuccessorContextProof const& proof,
            std::uint64_t nowActiveMs);
        handoff::HandoffCommandResult CompleteSessionHandoff(
            std::string const& handoffId,
            std::uint64_t expectedRecordVersion,
            handoff::HandoffCompletionRecheck const& recheck,
            std::uint64_t nowActiveMs);
        std::optional<handoff::HandoffRecord> GetSessionHandoff(
            std::string const& handoffId) const;
        bool HasActiveHandoffHold(
            std::string const& projectId,
            policy::CliId cliId) const;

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

        // Last confinement observation produced by a verified CLI launch in
        // this run, tied to the project it was observed under. Absent until a
        // launch has actually been verified; never filled from a request.
        std::optional<policy::ConfinementProof> confinementProof_;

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
