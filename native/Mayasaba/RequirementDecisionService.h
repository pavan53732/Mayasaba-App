#pragma once
// Layer 2: Authoritative Requirement, Decision, and Work-Request Services
// (pch-free, WinUI-independent).
//
// Invariants enforced:
// - CouncilEngine never binds a decision; only RequirementDecisionService owns
//   binding DecisionRecord persistence, RequirementRecord approvals, and
//   WorkRequestRecord authorizations.
// - Every decision carries one of HARD_LOCK, SOFT_DECISION, ASSUMPTION, OPEN.
// - ASSUMPTION and OPEN NEVER grant execution authority or satisfy a positive gate.
// - SOFT_DECISION never overrides an active non-quarantined HARD_LOCK.
// - HARD_LOCK / SOFT_DECISION require positive council candidate, adequate
//   verified/cited evidence, explicit UserApprovalProof, and PolicyVerdict::Permitted.
// - Historical records are append-only; supersession links backward via
//   predecessorDecisionId / predecessorRequirementId.
// - All authoritative digests use mayasaba-jcs-1 canonical JSON + lowercase SHA-256.

#include "CanonicalJson.h"
#include "NativeIds.h"
#include "Sha256Hex.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace mayasaba
{
    class Storage;
}

namespace mayasaba::decisions
{
    // ------------------------------------------------------------------
    // Shared deterministic canonical-JSON & UTC helpers for Layers 2/5/6
    // ------------------------------------------------------------------

    // Formats current UTC wall time as RFC 3339 with millisecond precision
    // (`YYYY-MM-DDTHH:MM:SS.mmmZ`) matching core.schema.json#/$defs/UtcTimestamp.
    std::string UtcTimestampNow();

    // Escapes a UTF-8 string into a JSON string literal (without surrounding quotes).
    std::string JsonEscape(std::string_view input);

    // Wraps a UTF-8 string in quotes with JSON escaping.
    std::string JsonQuote(std::string_view input);

    // Canonicalizes `rawJson` under `mayasaba-jcs-1` and returns lowercase hex SHA-256.
    // Fails closed with std::nullopt if canonicalization or BCrypt hashing fails.
    std::optional<std::string> ComputeJcsSha256(
        std::string_view rawJson,
        std::string* canonicalBytesOut = nullptr);

    // ------------------------------------------------------------------
    // Authoritative enums & proofs
    // ------------------------------------------------------------------

    enum class DecisionDisposition
    {
        HardLock = 0,
        SoftDecision,
        Assumption,
        Open,
    };

    char const* DecisionDispositionText(DecisionDisposition d) noexcept;
    std::optional<DecisionDisposition> ParseDecisionDisposition(std::string_view text) noexcept;

    enum class RequirementStatus
    {
        Proposed = 0,
        Approved,
        Superseded,
        Quarantined,
    };

    char const* RequirementStatusText(RequirementStatus s) noexcept;
    std::optional<RequirementStatus> ParseRequirementStatus(std::string_view text) noexcept;

    enum class WorkRequestStatus
    {
        Requested = 0,
        Validated,
        Authorized,
        Rejected,
        Blocked,
        Completed,
    };

    char const* WorkRequestStatusText(WorkRequestStatus s) noexcept;
    std::optional<WorkRequestStatus> ParseWorkRequestStatus(std::string_view text) noexcept;

    enum class PolicyVerdict
    {
        Permitted = 0,
        Denied,
    };

    struct PolicyCheckResult
    {
        PolicyVerdict verdict{ PolicyVerdict::Denied };
        std::string policyRuleId;
        std::string denyReasonEn;
    };

    struct UserApprovalProof
    {
        std::string approvalId;
        std::string commandId;
        std::string operationId;
        std::string projectId;
        std::uint64_t approvedEpoch{ 0 };
        std::string targetRecordId;
        std::string targetDigest;
        std::string contributionId;
        std::string issuedAtUtc;
        std::string expiresAtUtc; // Optional; empty means no expiry
        bool revoked{ false };
    };

    // Candidate outcome emitted by CouncilEngine. Never authoritative until
    // validated and committed by RequirementDecisionService.
    struct CandidateDecisionOutcome
    {
        std::string decisionPointId;
        std::string roundId;
        std::string projectId;
        std::uint64_t approvedEpoch{ 0 };
        std::string contextDigest;
        std::string externalOutcome; // "SYNTHESIZED" | "CONVERGED" | "CAP_REACHED" | "ESCALATED" | "SEALED_WITH_OPEN_QUESTION"
        std::string question;
        std::string chosenResolution;
        std::string rationale;
        std::vector<std::string> optionIds;
        std::vector<std::string> rejectedOptionIds;
        std::vector<std::string> residualRisks;
        std::vector<std::string> positionIds;
        std::vector<std::string> claimIds;
        std::vector<std::string> evidenceIds;
        std::string synthesisId;
        std::string synthesisDigest;
        std::string alternativeMatrixDigest;
        std::vector<std::string> affectedRequirementIds;
        std::vector<std::string> affectedContractIds;
        std::vector<std::string> affectedTaskIds;
        bool allPositiveGatesPassed{ false };
        bool evidenceAdequate{ false };
        bool hasUnresolvedFact{ false };
        bool hasUnresolvedUserChoice{ false };
    };

    // ------------------------------------------------------------------
    // Authoritative Records
    // ------------------------------------------------------------------

    struct RequirementRecord
    {
        std::string requirementId;
        std::string projectId;
        std::uint64_t version{ 1 };
        std::uint64_t approvedEpoch{ 0 };
        std::string contextDigest;
        std::string sourceContributionId;
        std::string sourceWorkRequestId;
        std::string title;
        std::string statement;
        std::vector<std::string> acceptanceCriteria;
        std::vector<std::string> linkedDecisionIds;
        RequirementStatus status{ RequirementStatus::Proposed };
        std::string predecessorRequirementId;
        std::string approvalId;
        std::string recordDigest;
        std::string createdAtUtc;
        std::string updatedAtUtc;
    };

    struct DecisionRecord
    {
        std::string decisionId;
        std::string projectId;
        std::string decisionPointId;
        std::string sourceRoundId;
        std::string sourceOutcome;
        std::uint64_t version{ 1 };
        std::uint64_t approvedEpoch{ 0 };
        std::string contextDigest;
        std::string question;
        std::string resolution;
        std::string rationale;
        std::vector<std::string> alternativesConsidered;
        std::vector<std::string> rejectedAlternatives;
        std::vector<std::string> residualRisks;
        std::vector<std::string> claimIds;
        std::vector<std::string> positionIds;
        std::vector<std::string> evidenceIds;
        std::string synthesisId;
        std::string synthesisDigest;
        std::string evaluationMatrixDigest;
        std::string authorityCommandId;
        std::string userApprovalId;
        DecisionDisposition disposition{ DecisionDisposition::Open };
        std::vector<std::string> affectedRequirementIds;
        std::vector<std::string> affectedContractIds;
        std::vector<std::string> affectedTaskIds;
        std::string predecessorDecisionId;
        bool quarantined{ false };
        std::string quarantineReasonEn;
        std::string schemaVersion{ "1.0.0" };
        std::string recordDigest;
        std::string createdAtUtc;
    };

    struct DecisionValidityAssessment
    {
        std::string assessmentId;
        std::string projectId;
        std::string decisionId;
        std::uint64_t evaluatedEpoch{ 0 };
        bool valid{ false };
        bool staleEvidence{ false };
        bool requirementConflict{ false };
        bool quarantined{ false };
        std::vector<std::string> invalidatedEvidenceIds;
        std::vector<std::string> affectedTaskIds;
        std::string summaryEn;
        std::string assessedAtUtc;
    };

    struct WorkRequestRecord
    {
        std::string workRequestId;
        std::string projectId;
        std::string contributionId;
        std::string operationId;
        std::string idempotencyKey;
        std::uint64_t approvedEpoch{ 0 };
        std::string contextDigest;
        std::string normalizedScope;
        std::vector<std::string> requirementIds;
        std::vector<std::string> decisionIds;
        WorkRequestStatus status{ WorkRequestStatus::Requested };
        std::string authorizationCommandId;
        std::string policyRuleId;
        std::string blockReasonEn;
        std::string recordDigest;
        std::string createdAtUtc;
        std::string updatedAtUtc;
    };

    // Durable owner record for one research assignment (Storage schema v8).
    // It mirrors mayasaba::ResearchAssignmentStorageRecord field for field so the
    // SQLite repository can delegate without a second representation. `state` is
    // one of AUTHORIZED | CONSUMED | REVOKED | STALE: a field on this record, not
    // an additional authoritative state machine (AGENTS.md §4.3).
    struct ResearchAssignmentRecord
    {
        std::string assignmentId;
        std::string projectId;
        std::string questionId;
        std::string questionEn;
        std::uint64_t approvedEpoch{ 0 };
        std::string contextDigest;
        std::string authorizedScopeDigest;
        std::string researchScope;
        std::string evidenceRequirements;
        std::string budgetRequirements;
        std::string state; // AUTHORIZED | CONSUMED | REVOKED | STALE
        std::string authorizationCommandId;
        std::string policyRuleId;
        std::string createdAtUtc;
        std::string updatedAtUtc;
    };

    struct ExecutionGateResult
    {
        bool authorized{ false };
        std::string errorCode;
        std::string reasonEn;
        std::vector<std::string> blockingDecisionIds;
        std::vector<std::string> blockingRequirementIds;
    };

    template <typename T>
    struct ServiceResult
    {
        bool ok{ false };
        bool duplicate{ false };
        std::string errorCode;
        std::string messageEn;
        std::optional<T> value;
    };

    // ------------------------------------------------------------------
    // Repository Interface + In-Memory & Standalone SQLite Adapters
    // ------------------------------------------------------------------

    class IRequirementDecisionRepository
    {
    public:
        virtual ~IRequirementDecisionRepository() = default;

        virtual bool SaveRequirement(RequirementRecord const& record, std::string& errorEn) = 0;
        virtual std::optional<RequirementRecord> GetRequirement(std::string const& requirementId) const = 0;
        virtual std::vector<RequirementRecord> ListRequirements(std::string const& projectId) const = 0;

        virtual bool SaveDecision(DecisionRecord const& record, std::string& errorEn) = 0;
        virtual std::optional<DecisionRecord> GetDecision(std::string const& decisionId) const = 0;
        virtual std::vector<DecisionRecord> ListDecisions(std::string const& projectId) const = 0;
        virtual bool SetDecisionQuarantine(std::string const& decisionId, bool quarantined,
                                           std::string const& reasonEn, std::string& errorEn) = 0;

        virtual bool SaveValidityAssessment(DecisionValidityAssessment const& assessment, std::string& errorEn) = 0;
        virtual std::vector<DecisionValidityAssessment> ListValidityAssessments(std::string const& decisionId) const = 0;

        virtual bool SaveWorkRequest(WorkRequestRecord const& record, std::string& errorEn) = 0;
        virtual std::optional<WorkRequestRecord> GetWorkRequest(std::string const& workRequestId) const = 0;
        virtual std::vector<WorkRequestRecord> ListWorkRequests(std::string const& projectId) const = 0;

        virtual bool SaveResearchAssignment(ResearchAssignmentRecord const& record, std::string& errorEn) = 0;
        virtual std::optional<ResearchAssignmentRecord> GetResearchAssignment(std::string const& assignmentId) const = 0;
        virtual std::vector<ResearchAssignmentRecord> ListResearchAssignments(std::string const& projectId) const = 0;

        virtual std::optional<std::pair<std::string, std::string>> FindIdempotency(std::string const& key) const = 0;
        virtual bool SaveIdempotency(std::string const& key, std::string const& payloadDigest,
                                     std::string const& resultRecordId, std::string& errorEn) = 0;
    };

    class InMemoryRequirementDecisionRepository final : public IRequirementDecisionRepository
    {
    public:
        bool SaveRequirement(RequirementRecord const& record, std::string& errorEn) override;
        std::optional<RequirementRecord> GetRequirement(std::string const& requirementId) const override;
        std::vector<RequirementRecord> ListRequirements(std::string const& projectId) const override;

        bool SaveDecision(DecisionRecord const& record, std::string& errorEn) override;
        std::optional<DecisionRecord> GetDecision(std::string const& decisionId) const override;
        std::vector<DecisionRecord> ListDecisions(std::string const& projectId) const override;
        bool SetDecisionQuarantine(std::string const& decisionId, bool quarantined,
                                   std::string const& reasonEn, std::string& errorEn) override;

        bool SaveValidityAssessment(DecisionValidityAssessment const& assessment, std::string& errorEn) override;
        std::vector<DecisionValidityAssessment> ListValidityAssessments(std::string const& decisionId) const override;

        bool SaveWorkRequest(WorkRequestRecord const& record, std::string& errorEn) override;
        std::optional<WorkRequestRecord> GetWorkRequest(std::string const& workRequestId) const override;
        std::vector<WorkRequestRecord> ListWorkRequests(std::string const& projectId) const override;

        bool SaveResearchAssignment(ResearchAssignmentRecord const& record, std::string& errorEn) override;
        std::optional<ResearchAssignmentRecord> GetResearchAssignment(std::string const& assignmentId) const override;
        std::vector<ResearchAssignmentRecord> ListResearchAssignments(std::string const& projectId) const override;

        std::optional<std::pair<std::string, std::string>> FindIdempotency(std::string const& key) const override;
        bool SaveIdempotency(std::string const& key, std::string const& payloadDigest,
                             std::string const& resultRecordId, std::string& errorEn) override;

    private:
        mutable std::mutex mutex_;
        std::unordered_map<std::string, RequirementRecord> requirements_;
        std::unordered_map<std::string, DecisionRecord> decisions_;
        std::unordered_map<std::string, std::vector<DecisionValidityAssessment>> assessments_;
        std::unordered_map<std::string, WorkRequestRecord> workRequests_;
        std::unordered_map<std::string, ResearchAssignmentRecord> researchAssignments_;
        std::unordered_map<std::string, std::pair<std::string, std::string>> idempotency_;
    };

    // Controller-backed SQLite repository delegating all durable state to Storage.
    class SqliteRequirementDecisionRepository final : public IRequirementDecisionRepository
    {
    public:
        explicit SqliteRequirementDecisionRepository(mayasaba::Storage& storage);
        ~SqliteRequirementDecisionRepository() override;

        SqliteRequirementDecisionRepository(SqliteRequirementDecisionRepository const&) = delete;
        SqliteRequirementDecisionRepository& operator=(SqliteRequirementDecisionRepository const&) = delete;

        bool SaveRequirement(RequirementRecord const& record, std::string& errorEn) override;
        std::optional<RequirementRecord> GetRequirement(std::string const& requirementId) const override;
        std::vector<RequirementRecord> ListRequirements(std::string const& projectId) const override;

        bool SaveDecision(DecisionRecord const& record, std::string& errorEn) override;
        std::optional<DecisionRecord> GetDecision(std::string const& decisionId) const override;
        std::vector<DecisionRecord> ListDecisions(std::string const& projectId) const override;
        bool SetDecisionQuarantine(std::string const& decisionId, bool quarantined,
                                   std::string const& reasonEn, std::string& errorEn) override;

        bool SaveValidityAssessment(DecisionValidityAssessment const& assessment, std::string& errorEn) override;
        std::vector<DecisionValidityAssessment> ListValidityAssessments(std::string const& decisionId) const override;

        bool SaveWorkRequest(WorkRequestRecord const& record, std::string& errorEn) override;
        std::optional<WorkRequestRecord> GetWorkRequest(std::string const& workRequestId) const override;
        std::vector<WorkRequestRecord> ListWorkRequests(std::string const& projectId) const override;

        bool SaveResearchAssignment(ResearchAssignmentRecord const& record, std::string& errorEn) override;
        std::optional<ResearchAssignmentRecord> GetResearchAssignment(std::string const& assignmentId) const override;
        std::vector<ResearchAssignmentRecord> ListResearchAssignments(std::string const& projectId) const override;

        std::optional<std::pair<std::string, std::string>> FindIdempotency(std::string const& key) const override;
        bool SaveIdempotency(std::string const& key, std::string const& payloadDigest,
                             std::string const& resultRecordId, std::string& errorEn) override;

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };

    // ------------------------------------------------------------------
    // RequirementDecisionService
    // ------------------------------------------------------------------

    class RequirementDecisionService final
    {
    public:
        explicit RequirementDecisionService(IRequirementDecisionRepository& repository);

        // Proposes a requirement linked to a persisted UserContribution.
        // Proposed requirements do NOT authorize execution until approved.
        ServiceResult<RequirementRecord> ProposeRequirement(
            std::string const& projectId,
            std::uint64_t approvedEpoch,
            std::string const& contextDigest,
            std::string const& sourceContributionId,
            std::string const& sourceWorkRequestId,
            std::string const& title,
            std::string const& statement,
            std::vector<std::string> const& acceptanceCriteria,
            std::string const& idempotencyKey);

        // Commits approval on a proposed requirement using explicit UserApprovalProof
        // and PolicyCheckResult.
        ServiceResult<RequirementRecord> ApproveRequirement(
            std::string const& projectId,
            std::string const& requirementId,
            std::uint64_t expectedEpoch,
            UserApprovalProof const& approval,
            PolicyCheckResult const& policyCheck,
            std::string const& idempotencyKey);

        // Commits a binding decision (HARD_LOCK / SOFT_DECISION) or non-binding
        // disposition (ASSUMPTION / OPEN) from a CouncilEngine CandidateDecisionOutcome.
        // Never allows ASSUMPTION/OPEN to authorize positive execution gates.
        // Enforces that SOFT_DECISION never overrides an active non-quarantined HARD_LOCK.
        ServiceResult<DecisionRecord> CommitDecisionFromCouncilCandidate(
            CandidateDecisionOutcome const& candidate,
            DecisionDisposition disposition,
            std::optional<UserApprovalProof> const& approval,
            PolicyCheckResult const& policyCheck,
            std::string const& commandId,
            std::string const& idempotencyKey,
            std::string const& predecessorDecisionId = "");

        // Explicitly reopens and supersedes a prior decision (including HARD_LOCK)
        // when authorized by user + FULL council + policy. Preserves historical record
        // append-only with backward predecessor link.
        ServiceResult<DecisionRecord> SupersedeDecision(
            std::string const& predecessorDecisionId,
            CandidateDecisionOutcome const& successorCandidate,
            DecisionDisposition newDisposition,
            UserApprovalProof const& approval,
            PolicyCheckResult const& policyCheck,
            std::string const& commandId,
            std::string const& idempotencyKey);

        // Evaluates cross-decision validity when evidence goes stale or requirements
        // conflict; quarantines affected decision without deleting or editing history.
        ServiceResult<DecisionValidityAssessment> AssessDecisionValidity(
            std::string const& projectId,
            std::string const& decisionId,
            std::uint64_t currentEpoch,
            std::vector<std::string> const& staleEvidenceIds,
            std::vector<std::string> const& conflictingRequirementIds);

        // Creates a scoped WorkRequest linked to a persisted contribution.
        ServiceResult<WorkRequestRecord> CreateWorkRequest(
            std::string const& projectId,
            std::string const& contributionId,
            std::string const& operationId,
            std::uint64_t approvedEpoch,
            std::string const& contextDigest,
            std::string const& normalizedScope,
            std::vector<std::string> const& requirementIds,
            std::vector<std::string> const& decisionIds,
            std::string const& idempotencyKey);

        // Authorizes a WorkRequest only when all linked requirements are APPROVED,
        // all linked decisions are binding (HARD_LOCK or SOFT_DECISION, never
        // ASSUMPTION or OPEN), non-quarantined, current-epoch, and policy permits.
        ServiceResult<WorkRequestRecord> AuthorizeWorkRequest(
            std::string const& workRequestId,
            std::uint64_t expectedEpoch,
            std::string const& commandId,
            PolicyCheckResult const& policyCheck);

        // Records the durable research assignment that authorizes one research
        // run. Refuses (writing nothing) an empty project, question, context
        // digest, scope or command, a zero approved epoch, or question/scope text
        // that fails the shared fail-closed English prose gate. Idempotent under
        // the caller's key: a retry with the same identity returns the existing
        // assignment, and a reused key with a different payload is refused.
        ServiceResult<ResearchAssignmentRecord> AuthorizeResearchAssignment(
            std::string const& projectId,
            std::uint64_t approvedEpoch,
            std::string const& contextDigest,
            std::string const& questionEn,
            std::string const& researchScope,
            std::string const& evidenceRequirements,
            std::string const& budgetRequirements,
            std::string const& authorizationCommandId,
            std::string const& idempotencyKey);

        // Positive execution gate check over requirement/decision sets.
        // Returns authorized=false if any decision is ASSUMPTION or OPEN,
        // quarantined, superseded, epoch-mismatched, or if any requirement is not APPROVED.
        ExecutionGateResult EvaluateExecutionGate(
            std::string const& projectId,
            std::uint64_t expectedEpoch,
            std::vector<std::string> const& requirementIds,
            std::vector<std::string> const& decisionIds,
            bool requireAtLeastOneBindingDecision = true) const;

        std::optional<RequirementRecord> GetRequirement(std::string const& requirementId) const;
        std::vector<RequirementRecord> ListRequirements(std::string const& projectId) const;
        std::optional<DecisionRecord> GetDecision(std::string const& decisionId) const;
        std::vector<DecisionRecord> ListDecisions(std::string const& projectId) const;
        bool IsDecisionSuperseded(std::string const& projectId, std::string const& decisionId) const;
        std::optional<WorkRequestRecord> GetWorkRequest(std::string const& workRequestId) const;

    private:
        IRequirementDecisionRepository& repo_;
        mutable std::mutex mutex_;

        static bool ValidateApprovalProof(
            UserApprovalProof const& approval,
            std::string const& expectedProjectId,
            std::uint64_t expectedEpoch,
            std::string const& expectedTargetId,
            std::string& errorCodeOut,
            std::string& messageEnOut);

        static std::optional<std::string> ComputeRequirementDigest(RequirementRecord const& r);
        static std::optional<std::string> ComputeDecisionDigest(DecisionRecord const& d);
        static std::optional<std::string> ComputeWorkRequestDigest(WorkRequestRecord const& w);
    };
}
