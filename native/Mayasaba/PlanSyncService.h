#pragma once
// Layer 2/5/6: Six-Step Engineering-Request Workflow & Plan Synchronization Barrier
// (pch-free, WinUI-independent).
//
// Coordinates:
// - Step 1: Persist authorized contribution & request identity; build immutable
//           RequestContextSnapshot.
// - Step 2: Assign identical request+context to all 3 CLIs (hermes, kilo-code,
//           claude-code) collecting independent requirements, material questions,
//           proposed plan steps, and acceptance checks before disclosure.
// - Step 3: Surface & resolve material questions (explicit user answers linked to
//           persisted contributions required; timeout/silence never counts as assent).
// - Step 4: Trigger & execute required FULL council decision points via CouncilEngine.
// - Step 5: Bind approved requirements, binding decisions (HARD_LOCK/SOFT_DECISION;
//           ASSUMPTION/OPEN strictly block execution), authorized WorkRequest,
//           GraphRevision, and proof-carrying TaskContract drafts via
//           RequirementDecisionService.
// - Step 6: Execute verified all-three plan & context synchronization barrier (#8)
//           checking exact approvedEpoch, graphRevision, and contextDigest for
//           all three CLIs before returning readyForTaskLeases == true. Transport ACK,
//           prose "understood", or stale/mismatched receipts strictly block leases.

#include "ContextSynchronizer.h"
#include "CouncilEngine.h"
#include "RequirementDecisionService.h"

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mayasaba::plansync
{
    enum class WorkflowStep
    {
        Initiated = 1,
        IntakeCollected = 2,
        QuestionsResolved = 3,
        CouncilCompleted = 4,
        PlanAuthorized = 5,
        BarrierSynchronized = 6,
        Blocked = 99,
    };

    char const* WorkflowStepText(WorkflowStep s) noexcept;

    enum class BarrierState
    {
        Created = 0,
        Waiting,
        Satisfied,
        Invalidated,
        Blocked,
        Released,
    };

    char const* BarrierStateText(BarrierState s) noexcept;

    // ------------------------------------------------------------------
    // Step 1: Engineering Request & Request Context Snapshot
    // ------------------------------------------------------------------

    struct EngineeringRequestInput
    {
        std::string projectId;
        std::string contributionId;
        std::string submissionId;
        std::string requestText;
        std::uint64_t approvedEpoch{ 0 };
        std::string projectRootPath;
        std::vector<std::string> attachmentDigests;
        std::string operationId;
        std::string idempotencyKey;
        bool contributionPersistedConfirmed{ false };
        bool projectOpen{ true };
    };

    struct RequestContextSnapshot
    {
        std::string snapshotId;
        std::string requestId;
        std::string projectId;
        std::uint64_t approvedEpoch{ 0 };
        std::string requestText;
        std::vector<std::string> attachmentDigests;
        std::string contextDigest;
        std::string createdAtUtc;
    };

    // ------------------------------------------------------------------
    // Step 2 & 3: Independent Intake & Material Questions
    // ------------------------------------------------------------------

    struct CliIntakeInput
    {
        gateway::Cli cli{ gateway::Cli::Hermes };
        std::string sessionId;
        std::string snapshotId;
        std::string contextDigest;
        std::vector<std::string> proposedRequirements;
        std::vector<std::string> constraints;
        std::vector<std::string> materialQuestions;
        std::vector<std::string> assumptions;
        std::vector<std::string> candidateSteps;
        std::vector<std::string> acceptanceChecks;
        std::vector<std::string> allowedTechnicalTokens;
    };

    struct CliIntakeRecord
    {
        std::string intakeId;
        std::string requestId;
        gateway::Cli cli{ gateway::Cli::Hermes };
        std::string sessionId;
        std::string snapshotId;
        std::string contextDigest;
        std::vector<std::string> proposedRequirements;
        std::vector<std::string> constraints;
        std::vector<std::string> materialQuestions;
        std::vector<std::string> assumptions;
        std::vector<std::string> candidateSteps;
        std::vector<std::string> acceptanceChecks;
        std::string intakeDigest;
        std::string submittedAtUtc;
    };

    struct MaterialQuestionRecord
    {
        std::string questionId;
        std::string requestId;
        std::string questionTextEn;
        std::vector<gateway::Cli> raisedByClis;
        bool resolved{ false };
        bool timedOut{ false };
        std::string answerContributionId;
        std::string answerText;
        std::string resolvedAtUtc;
    };

    // ------------------------------------------------------------------
    // Step 5: Graph Revision & Proof-Carrying TaskContract Drafts
    // ------------------------------------------------------------------

    struct TaskContractDraftInput
    {
        std::string titleEn;
        std::string scopeEn;
        gateway::Cli assignedCli{ gateway::Cli::Hermes };
        std::vector<std::string> requirementIds;
        std::vector<std::string> decisionIds;
        std::vector<std::string> dependencyTaskIds;
        std::vector<std::string> acceptanceOracles;
    };

    struct TaskContractDraft
    {
        std::string taskId;
        std::string projectId;
        std::uint64_t approvedEpoch{ 0 };
        std::uint64_t graphRevision{ 0 };
        std::string planningSnapshotDigest;
        std::string titleEn;
        std::string scopeEn;
        gateway::Cli assignedCli{ gateway::Cli::Hermes };
        std::vector<std::string> requirementIds;
        std::vector<std::string> decisionIds;
        std::vector<std::string> dependencyTaskIds;
        std::vector<std::string> acceptanceOracles;
        std::string contractDigest;
    };

    struct GraphRevisionRecord
    {
        std::string graphId;
        std::string projectId;
        std::string requestId;
        std::uint64_t approvedEpoch{ 0 };
        std::uint64_t graphRevision{ 1 };
        std::string planningSnapshotDigest;
        std::vector<TaskContractDraft> taskContracts;
        std::string graphDigest;
        std::string createdAtUtc;
    };

    // ------------------------------------------------------------------
    // Step 6: Plan Synchronization Snapshot, Receipts & Barrier (#8)
    // ------------------------------------------------------------------

    struct PlanApplicationReceipt
    {
        std::string receiptId;
        std::string barrierId;
        gateway::Cli cli{ gateway::Cli::Hermes };
        std::string sessionId;
        std::uint64_t approvedEpoch{ 0 };
        std::uint64_t graphRevision{ 0 };
        std::string contextDigest;
        bool isTransportAckOnly{ false };
        bool proseOnlyUnderstood{ false };
        std::vector<std::string> missingOrRejectedRefs;
        std::string appliedAtUtc;
    };

    struct PlanApplicationRecord
    {
        gateway::Cli cli{ gateway::Cli::Hermes };
        std::string sessionId;
        std::uint64_t approvedEpoch{ 0 };
        std::uint64_t graphRevision{ 0 };
        std::string contextDigest;
        std::string receiptId;
        bool verified{ false };
        std::string failureReasonEn;
        std::string appliedAtUtc;
    };

    struct SynchronizationBarrierRecord
    {
        std::string barrierId;
        std::string projectId;
        std::string requestId;
        std::uint64_t approvedEpoch{ 0 };
        std::uint64_t graphRevision{ 0 };
        // Digest of the authorized GraphRevision (the approved plan) and digest
        // of the frozen context snapshot. Both are bound into every application
        // nonce so a receipt cannot be reused against a different plan.
        std::string planDigest;
        std::string snapshotDigest;
        std::string contextSnapshotId;
        std::string contextDigest;
        BarrierState state{ BarrierState::Created };
        std::array<PlanApplicationRecord, 3> participants;
        std::string failureReasonEn;
        std::string createdAtUtc;
        std::string updatedAtUtc;
    };

    struct LeaseReadinessResult
    {
        bool readyForTaskLeases{ false };
        BarrierState barrierState{ BarrierState::Created };
        std::string errorCode;
        std::string reasonEn;
        std::vector<gateway::Cli> pendingOrMismatchedClis;
    };

    struct AuthorizePlanInput
    {
        std::uint64_t expectedEpoch{ 0 };
        std::string workScopeNormalized;
        std::vector<std::string> approvedRequirementIds;
        std::vector<std::string> decisionIds;
        std::vector<TaskContractDraftInput> taskContracts;
        decisions::PolicyCheckResult policyCheck;
        std::string authorizationCommandId;
        std::string workRequestIdempotencyKey;
    };

    struct EngineeringRequestRecord
    {
        std::string requestId;
        std::string projectId;
        std::string contributionId;
        std::string submissionId;
        std::string operationId;
        std::string idempotencyKey;
        std::uint64_t approvedEpoch{ 0 };
        WorkflowStep currentStep{ WorkflowStep::Initiated };
        RequestContextSnapshot requestContext;
        std::array<std::string, 3> assignedSessionIds;
        bool intakeDisclosed{ false };
        std::vector<CliIntakeRecord> intakes;
        std::vector<MaterialQuestionRecord> questions;
        std::vector<std::string> councilDecisionPointIds;
        std::string workRequestId;
        std::optional<GraphRevisionRecord> graphRevision;
        std::optional<PlanContextSnapshot> executionPlanSnapshot;
        std::string activeBarrierId;
        std::string blockedReasonEn;
        std::string createdAtUtc;
        std::string updatedAtUtc;
    };

    template <typename T>
    struct PlanSyncResult
    {
        bool ok{ false };
        bool duplicate{ false };
        std::string errorCode;
        std::string messageEn;
        std::optional<T> value;
    };

    // ------------------------------------------------------------------
    // Repository Interface + In-Memory & SQLite Implementations
    // ------------------------------------------------------------------

    // The plan-sync repository also supplies the Context Synchronizer's
    // persistence port. The SQLite implementation delegates those methods to
    // Storage; the in-memory implementation keeps equivalent state.
    class IPlanSyncRepository : public IContextSynchronizerStore
    {
    public:
        ~IPlanSyncRepository() override = default;

        virtual bool SaveRequest(EngineeringRequestRecord const& req, std::string& errorEn) = 0;
        virtual std::optional<EngineeringRequestRecord> GetRequest(std::string const& requestId) const = 0;
        virtual std::optional<EngineeringRequestRecord> FindRequestByIdempotency(std::string const& key) const = 0;

        virtual bool SaveBarrier(SynchronizationBarrierRecord const& barrier, std::string& errorEn) = 0;
        virtual std::optional<SynchronizationBarrierRecord> GetBarrier(std::string const& barrierId) const = 0;
    };

    class InMemoryPlanSyncRepository final : public IPlanSyncRepository
    {
    public:
        bool SaveRequest(EngineeringRequestRecord const& req, std::string& errorEn) override;
        std::optional<EngineeringRequestRecord> GetRequest(std::string const& requestId) const override;
        std::optional<EngineeringRequestRecord> FindRequestByIdempotency(std::string const& key) const override;

        bool SaveBarrier(SynchronizationBarrierRecord const& barrier, std::string& errorEn) override;
        std::optional<SynchronizationBarrierRecord> GetBarrier(std::string const& barrierId) const override;

        bool CreateContextSnapshot(
            PlanContextSnapshot const& snapshot, std::string& errorEn) override;
        std::optional<PlanContextSnapshot> LoadContextSnapshot(
            std::string const& snapshotId) const override;
        std::optional<PlanContextSnapshot> LoadContextSnapshotByDigest(
            std::string const& projectId, std::uint64_t approvedEpoch,
            std::string const& contextDigest) const override;
        std::vector<PlanContextSnapshot> LoadContextSnapshots(
            std::string const& projectId) const override;

        bool SaveContextApplication(PlanContextApplication const& application, std::string& errorEn) override;
        std::vector<PlanContextApplication> LoadContextApplicationsForSnapshot(
            std::string const& snapshotId) const override;
        ContextBarrierQuery QueryContextBarrier(
            std::string const& projectId, std::uint64_t approvedEpoch, std::string const& contextDigest) const override;
        bool AllThreeContextApplied(
            std::string const& projectId, std::uint64_t approvedEpoch,
            std::string const& contextDigest) const override;
        ContextInvalidationResult InvalidateProjectContexts(
            std::string const& projectId, std::optional<std::uint64_t> approvedEpoch,
            std::string const& reason) override;

        bool CreateApplicationNonce(
            ApplicationNonce const& nonce, std::string& errorEn) override;
        std::optional<ApplicationNonce> LoadApplicationNonce(
            std::string const& nonce) const override;
        ApplicationEvidenceStoreResult RecordApplicationEvidence(
            ApplicationNonce const& expected, ApplicationReceipt const& receipt,
            std::string& errorEn) override;
        std::vector<ApplicationReceipt> LoadApplicationReceipts(
            std::string const& barrierId) const override;

    private:
        mutable std::mutex mutex_;
        std::unordered_map<std::string, EngineeringRequestRecord> requests_;
        std::unordered_map<std::string, std::string> idempotencyIndex_;
        std::unordered_map<std::string, SynchronizationBarrierRecord> barriers_;
        std::unordered_map<std::string, PlanContextSnapshot> contextSnapshots_;
        std::unordered_map<std::string, PlanContextApplication> contextApplications_;
        std::unordered_set<std::string> invalidatedContexts_;
        std::unordered_map<std::string, ApplicationNonce> applicationNonces_;
        std::unordered_map<std::string, ApplicationReceipt> applicationReceipts_;
    };

    class SqlitePlanSyncRepository final : public IPlanSyncRepository
    {
    public:
        explicit SqlitePlanSyncRepository(mayasaba::Storage& storage);
        ~SqlitePlanSyncRepository() override;

        SqlitePlanSyncRepository(SqlitePlanSyncRepository const&) = delete;
        SqlitePlanSyncRepository& operator=(SqlitePlanSyncRepository const&) = delete;

        bool SaveRequest(EngineeringRequestRecord const& req, std::string& errorEn) override;
        std::optional<EngineeringRequestRecord> GetRequest(std::string const& requestId) const override;
        std::optional<EngineeringRequestRecord> FindRequestByIdempotency(std::string const& key) const override;

        bool SaveBarrier(SynchronizationBarrierRecord const& barrier, std::string& errorEn) override;
        std::optional<SynchronizationBarrierRecord> GetBarrier(std::string const& barrierId) const override;

        bool CreateContextSnapshot(
            PlanContextSnapshot const& snapshot, std::string& errorEn) override;
        std::optional<PlanContextSnapshot> LoadContextSnapshot(
            std::string const& snapshotId) const override;
        std::optional<PlanContextSnapshot> LoadContextSnapshotByDigest(
            std::string const& projectId, std::uint64_t approvedEpoch,
            std::string const& contextDigest) const override;
        std::vector<PlanContextSnapshot> LoadContextSnapshots(
            std::string const& projectId) const override;

        bool SaveContextApplication(PlanContextApplication const& application, std::string& errorEn) override;
        std::vector<PlanContextApplication> LoadContextApplicationsForSnapshot(
            std::string const& snapshotId) const override;
        ContextBarrierQuery QueryContextBarrier(
            std::string const& projectId, std::uint64_t approvedEpoch, std::string const& contextDigest) const override;
        bool AllThreeContextApplied(
            std::string const& projectId, std::uint64_t approvedEpoch,
            std::string const& contextDigest) const override;
        ContextInvalidationResult InvalidateProjectContexts(
            std::string const& projectId, std::optional<std::uint64_t> approvedEpoch,
            std::string const& reason) override;

        bool CreateApplicationNonce(
            ApplicationNonce const& nonce, std::string& errorEn) override;
        std::optional<ApplicationNonce> LoadApplicationNonce(
            std::string const& nonce) const override;
        ApplicationEvidenceStoreResult RecordApplicationEvidence(
            ApplicationNonce const& expected, ApplicationReceipt const& receipt,
            std::string& errorEn) override;
        std::vector<ApplicationReceipt> LoadApplicationReceipts(
            std::string const& barrierId) const override;

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };

    // ------------------------------------------------------------------
    // PlanSyncService
    // ------------------------------------------------------------------

    class PlanSyncService final
    {
    public:
        PlanSyncService(
            IPlanSyncRepository& repository,
            decisions::RequirementDecisionService& decisionService,
            council::CouncilEngine& councilEngine);

        // Step 1: Persists request identity & immutable RequestContextSnapshot
        // only after confirmed UserContribution persistence.
        PlanSyncResult<EngineeringRequestRecord> InitiateEngineeringRequest(
            EngineeringRequestInput const& input);

        // Step 2a: Assigns identical request + context snapshot to all 3 CLIs.
        PlanSyncResult<EngineeringRequestRecord> AssignIntakeToAllThree(
            std::string const& requestId,
            std::array<std::string, 3> const& sessionIds);

        // Step 2b: Records one CLI's independent intake analysis before disclosure.
        PlanSyncResult<EngineeringRequestRecord> SubmitIndependentIntake(
            std::string const& requestId,
            CliIntakeInput const& input);

        // Step 2c: Finalizes intake once all 3 CLIs submitted, clustering and
        // deduplicating material questions for Step 3.
        PlanSyncResult<EngineeringRequestRecord> FinalizeIntakeAndExtractQuestions(
            std::string const& requestId);

        // Step 3a: Records an explicit persisted-contribution answer to a question.
        PlanSyncResult<EngineeringRequestRecord> AnswerMaterialQuestion(
            std::string const& requestId,
            std::string const& questionId,
            std::string const& answerContributionId,
            std::string const& answerText,
            bool contributionPersistedConfirmed);

        // Step 3b: Explicitly marks question timeout (never counts as assent!).
        PlanSyncResult<EngineeringRequestRecord> RecordQuestionTimeout(
            std::string const& requestId,
            std::string const& questionId);

        // Step 3c: Verifies all material questions are explicitly answered before Step 4.
        PlanSyncResult<EngineeringRequestRecord> AdvancePastQuestionGate(
            std::string const& requestId);

        // Step 4a: Opens a required FULL council decision point for this request.
        council::CreateDecisionPointResult OpenRequiredCouncilPoint(
            std::string const& requestId,
            council::TriggerClass triggerClass,
            std::string const& normalizedSubject,
            std::string const& questionEn,
            std::vector<std::string> const& affectedAuthorityIds,
            std::string const& baselineContractDigest);

        // Step 4b: Confirms all registered council points reached eligible completion.
        PlanSyncResult<EngineeringRequestRecord> ConfirmCouncilPointsCompleted(
            std::string const& requestId);

        // Step 5: Authorizes WorkRequest, verifies approved requirements & binding
        // decisions (blocks on ASSUMPTION/OPEN), and creates GraphRevision +
        // proof-carrying TaskContractDrafts.
        PlanSyncResult<EngineeringRequestRecord> AuthorizePlanAndBuildGraph(
            std::string const& requestId,
            AuthorizePlanInput const& input);

        // Step 6a: Builds non-cyclic PlanContextSnapshot and opens all-three
        // SynchronizationBarrier (#8) in WAITING state.
        PlanSyncResult<SynchronizationBarrierRecord> OpenPlanSyncBarrier(
            std::string const& requestId,
            std::array<std::string, 3> const& sessionIds);

        // Step 6b (legacy projection): Processes one CLI's PlanApplicationReceipt.
        // Rejects transport ACK-only, prose "understood", missing references,
        // wrong session, or stale/mismatched epoch/graphRevision/contextDigest.
        // This path trusts the receipt's own flags and is retained only for
        // existing callers; the production workflow uses the nonce-bound path
        // below (`IssuePlanApplicationNonce` + `SubmitPlanApplicationEvidence`).
        PlanSyncResult<SynchronizationBarrierRecord> RecordPlanApplication(
            PlanApplicationReceipt const& receipt);

        // Step 6b (nonce-bound evidence): Issues one single-use nonce for this
        // barrier, CLI and session before the CLI is invoked.
        ContextResult<ApplicationNonce> IssuePlanApplicationNonce(
            std::string const& barrierId, gateway::Cli cli);

        // Step 6b (nonce-bound evidence): Controller-verifies the CLI's echo
        // against the issued nonce and the barrier's current baseline, consumes
        // the nonce at most once, records an APPLIED / ACK_ONLY / BLOCKED
        // receipt, and updates the barrier participant. Only APPLIED marks the
        // participant verified.
        struct PlanApplicationSubmissionResult
        {
            bool ok{ false };
            bool applied{ false };
            bool duplicate{ false };
            bool replayed{ false };
            bool ackOnly{ false };
            std::string errorCode;
            std::string reasonEn;
            std::string receiptId;
            std::string receiptState;
            std::string evidenceDigest;
            std::string observationMethod;
        };

        PlanApplicationSubmissionResult SubmitPlanApplicationEvidence(
            std::string const& barrierId,
            gateway::Cli cli,
            std::string const& sessionId,
            bool turnSucceeded,
            PlanApplicationEcho const& echo,
            std::string const& expectedNonce,
            std::string const& appliedAtUtc);

        // Step 6c: Evaluates whether barrier is satisfied/released and all 3 CLIs
        // match current epoch, graphRevision, and contextDigest before allowing task leases.
        LeaseReadinessResult EvaluateReadinessForTaskLeases(std::string const& requestId) const;

        // Invalidates active barrier and plan readiness on epoch or plan change.
        PlanSyncResult<SynchronizationBarrierRecord> InvalidateForEpochOrPlanChange(
            std::string const& requestId,
            std::string const& reasonEn);

        std::optional<EngineeringRequestRecord> GetRequest(std::string const& requestId) const;
        std::optional<SynchronizationBarrierRecord> GetBarrier(std::string const& barrierId) const;

    private:
        IPlanSyncRepository& repo_;
        decisions::RequirementDecisionService& decisionService_;
        council::CouncilEngine& councilEngine_;
        ContextSynchronizer contextSynchronizer_;
        mutable std::mutex mutex_;

        static std::optional<std::string> ComputeRequestContextDigest(RequestContextSnapshot const& snap);
        static std::optional<std::string> ComputeTaskContractDigest(TaskContractDraft const& draft);
        static std::optional<std::string> ComputeGraphDigest(GraphRevisionRecord const& graph);
    };
}
