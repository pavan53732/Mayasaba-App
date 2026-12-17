#pragma once
// Handoff Machine #9 (Layer 2 Orchestrator): durable scheduling hold and
// replacement coordination for one project-scoped CLI session by a distinct
// successor for the same project and CLI.
//
// Follows C03-HANDOFF-RECOVERY.md, C08 §9, and AGENTS.md §4.3:
// - States: FENCING_SOURCE -> AWAITING_SUCCESSOR -> SYNCHRONIZING ->
//           READY_TO_RELEASE -> COMPLETED, plus BLOCKED.
// - Never transfers a lease, retargets a live session, or mutates project epoch.
// - Missing proof, unresolved UNKNOWN outcomes, or expired bounds transition
//   to BLOCKED and preserve the Orchestrator scheduling hold.

#include "PolicyEngine.h"
#include "TaskDagEngine.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace mayasaba::handoff
{
    enum class HandoffState
    {
        Absent = 0,
        FencingSource,
        AwaitingSuccessor,
        Synchronizing,
        ReadyToRelease,
        Completed,
        Blocked
    };

    char const* HandoffStateName(HandoffState state) noexcept;
    HandoffState ParseHandoffState(std::string_view text) noexcept;

    enum class ResultKind
    {
        Committed = 0,
        Refused,
        Duplicate
    };

    struct HandoffRecord
    {
        std::string handoffId;
        std::string idempotencyKey;
        std::string requestDigest;
        std::string projectId;
        policy::CliId cliId{ policy::CliId::Unknown };
        std::string sourceSessionId;
        std::string successorSessionId;
        std::vector<std::string> rejectedSuccessorSessionIds;
        std::uint64_t approvedEpoch{ 0 };
        std::uint64_t graphRevision{ 0 };
        std::string snapshotDigest;
        std::vector<std::string> affectedOperationIds;

        HandoffState state{ HandoffState::Absent };
        HandoffState resumeTargetPhase{ HandoffState::FencingSource };
        bool holdActive{ false };
        std::uint64_t recordVersion{ 0 };
        std::uint64_t startedAtActiveMs{ 0 };
        std::uint64_t deadlineActiveMs{ 0 };

        // Tracked owner proofs.
        bool sourceLeasesFenced{ false };
        std::uint64_t sourceFenceFloor{ 0 };
        bool sourceRetiredByGateway{ false };
        bool sourceEffectsCeased{ false };
        bool successorProbed{ false };
        bool contextAndBarrierApplied{ false };

        policy::ErrorCode blockedErrorCode{ policy::ErrorCode::None };
        std::string blockedMessageEn;
    };

    struct BeginHandoffCommand
    {
        std::string idempotencyKey;
        std::string projectId;
        policy::CliId cliId{ policy::CliId::Unknown };
        std::string sourceSessionId;
        std::uint64_t approvedEpoch{ 0 };
        std::uint64_t graphRevision{ 0 };
        std::string snapshotDigest;
        std::vector<std::string> affectedOperationIds;
        bool projectOpen{ false };
        bool projectClosed{ false };
        bool startPermissionActive{ false };
        bool stopRequested{ false };
        std::uint64_t nowActiveMs{ 0 };
        std::uint64_t timeoutMs{ 600000ULL };
    };

    struct SourceFenceProof
    {
        bool allAffectedLeasesFenced{ false };
        bool gatewaySourceRetired{ false };
        bool attributableEffectsCeasedOrRevoked{ false };
        bool hasUnresolvedUnknownOutcome{ true }; // fail-closed default
    };

    struct SuccessorAttachmentProof
    {
        std::string successorSessionId;
        std::string projectId;
        policy::CliId cliId{ policy::CliId::Unknown };
        bool nativeProbePassed{ false };
        bool sessionHealthy{ false };
        bool sourceFenceVerified{ false };
        bool projectOpen{ false };
        bool startPermissionActive{ false };
        bool stopRequested{ false };
    };

    struct SuccessorContextProof
    {
        std::string successorSessionId;
        std::uint64_t appliedEpoch{ 0 };
        std::uint64_t appliedGraphRevision{ 0 };
        std::string appliedSnapshotDigest;
        bool planApplied{ false };
        bool affectedAllThreeBarrierSatisfied{ false };
        bool evidenceIsApplicationNotAckOnly{ false };
    };

    struct HandoffCompletionRecheck
    {
        bool sourceStillFencedAndRetired{ false };
        bool hasUnresolvedUnknownEffects{ true }; // fail-closed default
        bool successorStillHealthy{ false };
        bool projectOpen{ false };
        bool startPermissionActive{ false };
        bool stopRequested{ false };
        std::uint64_t currentEpoch{ 0 };
        std::uint64_t currentGraphRevision{ 0 };
        std::string currentSnapshotDigest;
        bool barrierStillSatisfied{ false };
    };

    struct ResumeHandoffCommand
    {
        bool projectOpen{ false };
        bool startPermissionActive{ false };
        bool stopRequested{ false };
        bool sourceFenceStillValid{ false };
        bool priorSuccessorFailed{ false };
        bool priorSuccessorRetiredAndFenced{ false };
        bool successorStillValid{ false };
        bool contextAndBarrierStillApplied{ false };
        std::uint64_t newDeadlineActiveMs{ 0 };
    };

    struct HandoffCommandResult
    {
        ResultKind resultKind{ ResultKind::Refused };
        policy::ErrorCode errorCode{ policy::ErrorCode::None };
        std::string messageEn;
        std::optional<HandoffRecord> record;
    };

    class HandoffManager
    {
    public:
        HandoffManager() = default;

        HandoffCommandResult BeginSessionHandoff(
            BeginHandoffCommand const& cmd,
            tasks::TaskDagEngine& taskEngine);

        HandoffCommandResult ConfirmSourceFenced(
            std::string const& handoffId,
            std::uint64_t expectedRecordVersion,
            SourceFenceProof const& proof,
            tasks::TaskDagEngine const& taskEngine,
            std::uint64_t nowActiveMs);

        HandoffCommandResult AttachSuccessor(
            std::string const& handoffId,
            std::uint64_t expectedRecordVersion,
            SuccessorAttachmentProof const& proof,
            std::uint64_t nowActiveMs);

        HandoffCommandResult ConfirmSuccessorApplied(
            std::string const& handoffId,
            std::uint64_t expectedRecordVersion,
            SuccessorContextProof const& proof,
            std::uint64_t nowActiveMs);

        HandoffCommandResult CompleteSessionHandoff(
            std::string const& handoffId,
            std::uint64_t expectedRecordVersion,
            HandoffCompletionRecheck const& recheck,
            tasks::TaskDagEngine& taskEngine,
            std::uint64_t nowActiveMs);

        HandoffCommandResult BlockSessionHandoff(
            std::string const& handoffId,
            std::uint64_t expectedRecordVersion,
            policy::ErrorCode reasonCode,
            std::string const& messageEn);

        HandoffCommandResult ResumeSessionHandoff(
            std::string const& handoffId,
            std::uint64_t expectedRecordVersion,
            ResumeHandoffCommand const& cmd,
            std::uint64_t nowActiveMs);

        // Checks whether a nonterminal handoff exceeded its deadline; if so,
        // transitions to BLOCKED while keeping the scheduling hold intact.
        HandoffCommandResult EnforceDeadline(
            std::string const& handoffId,
            std::uint64_t nowActiveMs);

        // Explicit Stop acts immediately without claiming source cessation or releasing holds.
        void RecordStopRequested(std::string const& projectId);

        // Restores a durable handoff record from Storage on launch reconciliation.
        void RestoreHandoff(HandoffRecord const& record);

        std::optional<HandoffRecord> GetHandoff(std::string const& handoffId) const;
        std::optional<HandoffRecord> FindByIdempotencyKey(std::string const& idempotencyKey) const;
        bool HasActiveHold(std::string const& projectId, policy::CliId cliId) const;

    private:
        HandoffCommandResult BlockInternalLocked(
            HandoffRecord& rec,
            policy::ErrorCode code,
            std::string messageEn);

        std::map<std::string, HandoffRecord> handoffs_;
        std::map<std::string, std::string> idempotencyIndex_; // key -> handoffId
        std::uint64_t nextOrdinal_{ 1 };
    };
}
