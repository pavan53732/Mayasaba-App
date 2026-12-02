#pragma once
// Layer 5: FULL Three-Agent Council Engine (pch-free, WinUI-independent).
//
// Enforces C02 (FULL Council D1/D2/D3), C08 (State Machine #7), and C11
// (Council Decision Quality):
// - Strictly FULL council only across all three CLIs (Hermes, Kilo Code, Claude Code).
//   Never falls back to 1 or 2 agents (`BLOCKED_MISSING_PARTICIPANT`).
// - Atomic project-local decision-point ordinal `d` and D1 role rotation
//   i = (d + r - 1) mod 3 assigned before proposal collection.
// - D-04 trigger registry deduplication key under mayasaba-jcs-1.
// - Exact round phases: 3 independent frozen proposals -> 6 directed cross-critiques
//   -> routed rebuttals + immutable predecessor-linked revisions -> chair synthesis
//   with C11 6-slot Claim-to-Critique Coverage Matrix -> both non-chair exact-digest
//   synthesis reviews -> D-03 10-row termination precedence.
// - Conversational peer reviews cannot substitute for council critiques.
// - English prose gate (`IsEnglishAgentProse`) enforced fail-closed on all outputs.
// - CouncilEngine NEVER binds a decision directly; it emits CandidateDecisionOutcome
//   for RequirementDecisionService to validate and persist.

#include "AgentGateway.h"
#include "RequirementDecisionService.h"

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace mayasaba::council
{
    constexpr std::uint32_t kMaxRoundsPerDecisionPoint = 5;

    enum class CouncilRoundPhase
    {
        Allocated = 0,
        CollectingProposals,
        ProposalsFrozen,
        CollectingCritiques,
        CollectingRebuttals,
        Synthesizing,
        AwaitingSynthesisReviews,
        Complete,
        Blocked,
        Paused,
    };

    char const* CouncilRoundPhaseText(CouncilRoundPhase phase) noexcept;

    enum class TriggerClass
    {
        LifecycleGate = 0,
        ExecutionOrValidationEvent,
        UserDecisionReopening,
        MaterialScopeChange,
        NonMaterial,
    };

    char const* TriggerClassText(TriggerClass tc) noexcept;

    enum class SubmissionOrigin
    {
        CouncilChannel = 0,
        ConversationalPeerReview,
        ConversationalResponse,
    };

    enum class ClaimClassification
    {
        EmpiricalObservation = 0,
        AuthoritativeConstraint,
        LogicalInference,
        UserPreference,
        Assumption,
    };

    char const* ClaimClassificationText(ClaimClassification c) noexcept;

    enum class EvidenceState
    {
        Supported = 0,
        Inconclusive,
        Contradicted,
        Stale,
    };

    enum class ComputedEvidenceGrade
    {
        Assumption = 0,
        Cited,
        Verified,
    };

    enum class CritiqueDisposition
    {
        ResolvedByRevision = 0,
        RefutedByEvidence,
        SurvivingTradeOff,
        UnresolvedFact,
        UnresolvedChallenge,
    };

    char const* CritiqueDispositionText(CritiqueDisposition d) noexcept;

    enum class SynthesisReviewDisposition
    {
        Accept = 0,
        RequestRevision,
        Block,
    };

    enum class ContinueCause
    {
        None = 0,
        PositionSetChanged,
        MaterialConflictRequiresReview,
        ConvergenceConfirmationPending,
    };

    char const* ContinueCauseText(ContinueCause c) noexcept;

    // Exactly the 5 externally reported round outcomes in C02 / System Description §5.
    enum class ExternalRoundOutcome
    {
        None = 0,
        Converged,
        Synthesized,
        CapReached,
        Escalated,
        SealedWithOpenQuestion,
    };

    char const* ExternalRoundOutcomeText(ExternalRoundOutcome o) noexcept;

    enum class QualityGateOutcome
    {
        ParticipationIncomplete = 0,
        QualityRefused,
        EvidenceBlocked,
        D03OpenFact,
        D03Escalated,
        D03Continue,
        EligibleSynthesis,
        EligibleConvergence,
        HoldAuthority,
        StaleReviewRefused,
        CapReached,
        Blocked,
    };

    char const* QualityGateOutcomeText(QualityGateOutcome q) noexcept;

    enum class CritiqueSlot
    {
        HermesToKilo = 0,
        HermesToClaude,
        KiloToHermes,
        KiloToClaude,
        ClaudeToHermes,
        ClaudeToKilo,
    };

    char const* CritiqueSlotText(CritiqueSlot s) noexcept;
    std::pair<gateway::Cli, gateway::Cli> CritiqueSlotEndpoints(CritiqueSlot s) noexcept;
    std::optional<CritiqueSlot> FindCritiqueSlot(gateway::Cli reviewer, gateway::Cli target) noexcept;

    // ------------------------------------------------------------------
    // Evidence & Claim Quality Structures (C11)
    // ------------------------------------------------------------------

    struct EvidenceRecord
    {
        std::string evidenceId;
        // Distinct underlying observation identity (used to deduplicate repeated
        // citations to the identical experiment/log per CQ08).
        std::string observationIdentity;
        bool controllerVerified{ false };
        EvidenceState state{ EvidenceState::Inconclusive };
        std::string sourceLabel;
        std::string contentDigest;
        std::string observedAtUtc;
    };

    struct ClaimInput
    {
        std::string claimId; // Optional; allocated if empty
        ClaimClassification classification{ ClaimClassification::Assumption };
        bool loadBearing{ true };
        EvidenceState evidenceState{ EvidenceState::Inconclusive };
        std::vector<std::string> sourceIds;
        std::vector<std::string> premiseClaimIds;
        std::vector<std::string> contradictingEvidenceIds;
        std::string authorityId;
        std::string inferenceRule;
        std::string adequacyNote;
        std::string statementEn;
    };

    struct ClaimQualityRecord
    {
        std::string claimId;
        std::string positionId;
        std::string contextDigest;
        ClaimClassification classification{ ClaimClassification::Assumption };
        bool loadBearing{ true };
        EvidenceState evidenceState{ EvidenceState::Inconclusive };
        ComputedEvidenceGrade computedGrade{ ComputedEvidenceGrade::Assumption };
        std::vector<std::string> sourceIds;
        std::vector<std::string> premiseClaimIds;
        std::vector<std::string> contradictingEvidenceIds;
        std::string authorityId;
        std::string inferenceRule;
        std::string adequacyNote;
        std::string statementEn;
    };

    // ------------------------------------------------------------------
    // Council Round Records
    // ------------------------------------------------------------------

    struct SessionBaselineProof
    {
        gateway::Cli cli{ gateway::Cli::Hermes };
        std::string sessionId;
        std::uint64_t approvedEpoch{ 0 };
        std::string contextDigest;
        bool synchronized{ false };
    };

    struct RoleAssignment
    {
        std::uint64_t projectPointOrdinal{ 0 };
        std::uint32_t roundNumber{ 1 };
        gateway::Cli chairProposer{ gateway::Cli::Hermes };
        gateway::Cli skeptic{ gateway::Cli::KiloCode };
        gateway::Cli verifier{ gateway::Cli::ClaudeCode };
        std::string assignmentDigest;
    };

    struct CouncilProposalInput
    {
        gateway::Cli cli{ gateway::Cli::Hermes };
        std::string sessionId;
        std::uint64_t approvedEpoch{ 0 };
        std::string contextDigest;
        SubmissionOrigin origin{ SubmissionOrigin::CouncilChannel };
        bool isReaffirmationOrRevision{ false };
        std::string predecessorPositionId;
        std::string proposedOptionId;
        std::string optionTitleEn;
        std::string rationaleEn;
        std::string expectedCostEn;
        std::string risksEn;
        std::string reversibilityEn;
        std::vector<std::string> affectedRequirementIds;
        std::vector<ClaimInput> claims;
        std::vector<std::string> allowedTechnicalTokens;
    };

    struct FrozenPosition
    {
        std::string positionId;
        std::string decisionPointId;
        std::string roundId;
        gateway::Cli cli{ gateway::Cli::Hermes };
        std::string sessionId;
        std::uint64_t approvedEpoch{ 0 };
        std::string contextDigest;
        std::string predecessorPositionId;
        std::string proposedOptionId;
        std::string optionTitleEn;
        std::string rationaleEn;
        std::string expectedCostEn;
        std::string risksEn;
        std::string reversibilityEn;
        std::vector<std::string> affectedRequirementIds;
        std::vector<ClaimQualityRecord> claims;
        std::string positionDigest;
        std::string frozenAtUtc;
    };

    struct DirectedCritiqueAssignment
    {
        std::string assignmentId;
        CritiqueSlot slot{ CritiqueSlot::HermesToKilo };
        gateway::Cli reviewerCli{ gateway::Cli::Hermes };
        gateway::Cli targetCli{ gateway::Cli::KiloCode };
        std::string targetPositionId;
        bool completed{ false };
        std::string critiqueId;
    };

    struct CritiqueInput
    {
        gateway::Cli reviewerCli{ gateway::Cli::Hermes };
        gateway::Cli targetCli{ gateway::Cli::KiloCode };
        std::string targetPositionId;
        std::vector<std::string> targetClaimIds;
        std::uint64_t approvedEpoch{ 0 };
        std::string contextDigest;
        SubmissionOrigin origin{ SubmissionOrigin::CouncilChannel };
        bool isAckOnly{ false };
        bool blocksPositiveResult{ false };
        std::string summaryEn;
        std::string failureConditionEn;
        std::string falsifiableCheckEn;
        std::vector<std::string> evidenceIds;
        std::vector<std::string> allowedTechnicalTokens;
    };

    struct CritiqueRecord
    {
        std::string critiqueId;
        std::string assignmentId;
        CritiqueSlot slot{ CritiqueSlot::HermesToKilo };
        gateway::Cli reviewerCli{ gateway::Cli::Hermes };
        gateway::Cli targetCli{ gateway::Cli::KiloCode };
        std::string targetPositionId;
        std::vector<std::string> targetClaimIds;
        std::string contextDigest;
        bool blocksPositiveResult{ false };
        std::string summaryEn;
        std::string failureConditionEn;
        std::string falsifiableCheckEn;
        std::vector<std::string> evidenceIds;
        std::string critiqueDigest;
        std::string createdAtUtc;
    };

    struct RebuttalInput
    {
        gateway::Cli authorCli{ gateway::Cli::Hermes };
        std::string targetCritiqueId;
        std::string targetPositionId;
        std::uint64_t approvedEpoch{ 0 };
        std::string contextDigest;
        std::string rebuttalEn;
        bool createRevision{ false };
        std::string revisedRationaleEn;
        std::vector<ClaimInput> revisedClaims;
        std::vector<std::string> allowedTechnicalTokens;
    };

    struct PositionRevision
    {
        std::string revisionId;
        std::string decisionPointId;
        std::string roundId;
        gateway::Cli authorCli{ gateway::Cli::Hermes };
        std::string predecessorPositionId;
        std::string rebuttalId;
        std::string rationaleEn;
        std::vector<ClaimQualityRecord> claims;
        std::string revisionDigest;
        std::string createdAtUtc;
    };

    struct RebuttalRecord
    {
        std::string rebuttalId;
        std::string roundId;
        gateway::Cli authorCli{ gateway::Cli::Hermes };
        std::string targetCritiqueId;
        std::string targetPositionId;
        std::string rebuttalEn;
        std::string successorRevisionId;
        std::string createdAtUtc;
    };

    struct DirectedCritiqueCoverage
    {
        CritiqueSlot slot{ CritiqueSlot::HermesToKilo };
        std::string critiqueId;
        std::string targetPositionId;
        std::vector<std::string> targetClaimIds;
        std::string contextDigest;
        CritiqueDisposition disposition{ CritiqueDisposition::UnresolvedChallenge };
        std::vector<std::string> evidenceIds;
        std::vector<std::string> tradeoffIds;
        std::string checksSummaryEn;
        std::string successorRevisionId;
        std::string factualQuestionId;
    };

    struct SynthesisInput
    {
        gateway::Cli chairCli{ gateway::Cli::Hermes };
        std::uint64_t approvedEpoch{ 0 };
        std::string contextDigest;
        std::vector<std::string> survivingPositionIds;
        std::string summaryEn;
        std::string rationaleEn;
        std::string proposedResolutionEn;
        std::vector<DirectedCritiqueCoverage> coverageMatrix;
        std::vector<std::string> sharedAssumptionChallengeIds;
        std::vector<std::string> allowedTechnicalTokens;
    };

    struct SynthesisRecord
    {
        std::string synthesisId;
        std::string decisionPointId;
        std::string roundId;
        gateway::Cli chairCli{ gateway::Cli::Hermes };
        std::uint64_t approvedEpoch{ 0 };
        std::string contextDigest;
        std::vector<std::string> survivingPositionIds;
        std::string summaryEn;
        std::string rationaleEn;
        std::string proposedResolutionEn;
        std::vector<DirectedCritiqueCoverage> coverageMatrix;
        std::vector<std::string> sharedAssumptionChallengeIds;
        std::uint32_t revisionNumber{ 1 };
        std::string synthesisDigest;
        std::string coverageDigest;
        std::string alternativeMatrixDigest;
        std::string createdAtUtc;
    };

    struct SynthesisReviewInput
    {
        gateway::Cli reviewerCli{ gateway::Cli::KiloCode };
        std::string synthesisId;
        std::string synthesisDigest;
        std::string coverageDigest;
        std::uint64_t approvedEpoch{ 0 };
        std::string contextDigest;
        SubmissionOrigin origin{ SubmissionOrigin::CouncilChannel };
        SynthesisReviewDisposition disposition{ SynthesisReviewDisposition::Accept };
        std::string notesEn;
        std::vector<std::string> allowedTechnicalTokens;
    };

    struct SynthesisReviewProof
    {
        std::string reviewId;
        gateway::Cli reviewerCli{ gateway::Cli::KiloCode };
        std::string synthesisId;
        std::string synthesisDigest;
        std::string coverageDigest;
        SynthesisReviewDisposition disposition{ SynthesisReviewDisposition::Accept };
        std::string notesEn;
        std::string createdAtUtc;
    };

    struct ConflictMatrixEntry
    {
        std::string requirementOrSubjectId;
        std::string hermesStance;
        std::string kiloCodeStance;
        std::string claudeCodeStance;
        std::string conflictSummaryEn;
    };

    struct ChoiceExplanationPacket
    {
        std::string decisionPointId;
        std::string packetKind; // "USER_CHOICE" | "OPEN_FACT" | "CAP_REACHED_EXPLANATION"
        std::string questionEn;
        std::vector<std::string> optionIds;
        std::vector<std::string> tradeoffIds;
        std::vector<std::string> sourceEvidenceIds;
        std::vector<std::string> unresolvedFactIds;
        std::string scopeDigest;
        std::string nextActionEn;
    };

    struct EscalationPacket
    {
        std::string decisionPointId;
        std::string roundId;
        std::string questionEn;
        std::vector<std::string> competingPositionIds;
        std::vector<ConflictMatrixEntry> conflictMatrix;
        std::string advisoryRecommendationEn;
        std::string timeoutBehavior{ "PAUSE" };
        ChoiceExplanationPacket choicePacket;
    };

    struct DecisionEvaluationAlternative
    {
        std::string optionId;
        std::string titleEn;
        std::string originatingPositionId;
        std::string expectedCostEn;
        std::string risksEn;
        std::string reversibilityEn;
        bool violatesHardConstraint{ false };
        std::string constraintViolationEn;
    };

    struct DecisionEvaluationMatrix
    {
        std::string decisionPointId;
        std::string roundId;
        std::string contextDigest;
        std::vector<DecisionEvaluationAlternative> alternatives;
        std::string matrixDigest;
    };

    struct SynthesisQualityPacket
    {
        std::string decisionPointId;
        std::string roundId;
        std::string contextDigest;
        std::string synthesisDigest;
        std::string coverageDigest;
        std::string frozenProposalDigest;
        std::vector<std::string> survivingPositionIds;
        std::vector<ClaimQualityRecord> claimQuality;
        std::vector<DirectedCritiqueCoverage> critiqueCoverage;
        std::vector<SynthesisReviewProof> synthesisReviews;
        std::vector<std::string> sharedAssumptionChallenges;
        std::string alternativeMatrixDigest;
        std::string evidenceAdequacy;     // "PASS" | "INCONCLUSIVE" | "FAIL"
        std::string conflictCoverage;     // "PASS" | "INCONCLUSIVE" | "FAIL"
        std::string authorityConsistency; // "PASS" | "INCONCLUSIVE" | "FAIL"
    };

    struct CouncilRoundRecord
    {
        std::string roundId;
        std::string decisionPointId;
        std::string projectId;
        std::uint64_t projectPointOrdinal{ 0 };
        std::uint32_t roundNumber{ 1 };
        std::uint64_t approvedEpoch{ 0 };
        std::string contextDigest;
        std::string baselineContextDigest;
        RoleAssignment roles;
        CouncilRoundPhase phase{ CouncilRoundPhase::Allocated };
        bool proposalsDisclosed{ false };
        std::string frozenProposalDigest;
        std::vector<FrozenPosition> proposals;
        std::vector<DirectedCritiqueAssignment> critiqueAssignments;
        std::vector<CritiqueRecord> critiques;
        std::vector<RebuttalRecord> rebuttals;
        std::vector<PositionRevision> revisions;
        std::optional<SynthesisRecord> synthesis;
        std::vector<SynthesisReviewProof> synthesisReviews;
        std::string comparablePositionDigest;
        ExternalRoundOutcome externalOutcome{ ExternalRoundOutcome::None };
        ContinueCause continueCause{ ContinueCause::None };
        std::string blockedReasonEn;
        std::string createdAtUtc;
        std::string updatedAtUtc;
    };

    struct DecisionPointRecord
    {
        std::string decisionPointId;
        std::string projectId;
        std::uint64_t projectPointOrdinal{ 0 };
        std::string triggerKey;
        TriggerClass triggerClass{ TriggerClass::LifecycleGate };
        std::string normalizedSubject;
        std::string questionEn;
        std::uint64_t approvedEpoch{ 0 };
        std::string contextDigest;
        std::vector<std::string> affectedAuthorityIds;
        std::string baselineContractDigest;
        std::string predecessorDecisionId;
        bool terminal{ false };
        ExternalRoundOutcome terminalOutcome{ ExternalRoundOutcome::None };
        std::uint32_t currentRoundNumber{ 1 };
        std::vector<std::string> roundIds;
        std::string createdAtUtc;
    };

    struct CreateDecisionPointRequest
    {
        std::string projectId;
        TriggerClass triggerClass{ TriggerClass::LifecycleGate };
        std::string normalizedSubject;
        std::string questionEn;
        std::uint64_t approvedEpoch{ 0 };
        std::string contextDigest;
        std::vector<std::string> affectedAuthorityIds;
        std::string baselineContractDigest;
        std::string predecessorDecisionId;
    };

    struct CreateDecisionPointResult
    {
        bool ok{ false };
        bool duplicate{ false };
        std::string errorCode;
        std::string messageEn;
        std::optional<DecisionPointRecord> point;
        std::optional<CouncilRoundRecord> initialRound;
    };

    struct RoundOperationResult
    {
        bool ok{ false };
        std::string errorCode;
        std::string messageEn;
        std::optional<CouncilRoundRecord> round;
    };

    struct RoundSealEvaluationInput
    {
        bool emergencyPauseActive{ false };
        bool emergencyStopActive{ false };
        bool authorityValid{ true };
        bool unsafePhysicalEffect{ false };
        bool policyFailed{ false };
        bool priorHardLockConflict{ false };
        bool deadlineExpired{ false };
        bool boundedInvestigationExhausted{ false };
        std::vector<std::string> unresolvedFactIds;
        std::vector<std::string> userTradeoffOptionIds;
        std::vector<EvidenceRecord> evidenceStore;
    };

    struct RoundSealResult
    {
        bool sealed{ false };
        bool ok{ false };
        CouncilRoundPhase phase{ CouncilRoundPhase::Blocked };
        ExternalRoundOutcome externalOutcome{ ExternalRoundOutcome::None };
        ContinueCause continueCause{ ContinueCause::None };
        QualityGateOutcome qualityGate{ QualityGateOutcome::Blocked };
        bool nextRoundOpened{ false };
        std::string nextRoundId;
        std::vector<std::string> missingObligations;
        std::string errorCode;
        std::string messageEn;
        std::optional<DecisionEvaluationMatrix> evaluationMatrix;
        std::optional<SynthesisQualityPacket> qualityPacket;
        std::optional<ChoiceExplanationPacket> choicePacket;
        std::optional<EscalationPacket> escalationPacket;
        // Emitted only when positive (SYNTHESIZED or CONVERGED) and all gates pass.
        // Never directly bound by CouncilEngine; caller passes to RequirementDecisionService.
        std::optional<decisions::CandidateDecisionOutcome> candidateOutcome;
    };

    // ------------------------------------------------------------------
    // Council Repository Interface + In-Memory & SQLite Implementations
    // ------------------------------------------------------------------

    class ICouncilRepository
    {
    public:
        virtual ~ICouncilRepository() = default;

        virtual std::uint64_t AllocateProjectPointOrdinal(std::string const& projectId) = 0;
        virtual bool SaveDecisionPoint(DecisionPointRecord const& point, std::string& errorEn) = 0;
        virtual std::optional<DecisionPointRecord> GetDecisionPoint(std::string const& decisionPointId) const = 0;
        virtual std::optional<DecisionPointRecord> FindNonterminalByTriggerKey(std::string const& triggerKey) const = 0;
        virtual std::vector<DecisionPointRecord> ListDecisionPoints(std::string const& projectId) const = 0;

        virtual bool SaveRound(CouncilRoundRecord const& round, std::string& errorEn) = 0;
        virtual std::optional<CouncilRoundRecord> GetRound(std::string const& roundId) const = 0;
        virtual std::vector<CouncilRoundRecord> ListRoundsForPoint(std::string const& decisionPointId) const = 0;
    };

    class InMemoryCouncilRepository final : public ICouncilRepository
    {
    public:
        std::uint64_t AllocateProjectPointOrdinal(std::string const& projectId) override;
        bool SaveDecisionPoint(DecisionPointRecord const& point, std::string& errorEn) override;
        std::optional<DecisionPointRecord> GetDecisionPoint(std::string const& decisionPointId) const override;
        std::optional<DecisionPointRecord> FindNonterminalByTriggerKey(std::string const& triggerKey) const override;
        std::vector<DecisionPointRecord> ListDecisionPoints(std::string const& projectId) const override;

        bool SaveRound(CouncilRoundRecord const& round, std::string& errorEn) override;
        std::optional<CouncilRoundRecord> GetRound(std::string const& roundId) const override;
        std::vector<CouncilRoundRecord> ListRoundsForPoint(std::string const& decisionPointId) const override;

    private:
        mutable std::mutex mutex_;
        std::unordered_map<std::string, std::uint64_t> ordinals_;
        std::unordered_map<std::string, DecisionPointRecord> points_;
        std::unordered_map<std::string, CouncilRoundRecord> rounds_;
    };

    class SqliteCouncilRepository final : public ICouncilRepository
    {
    public:
        explicit SqliteCouncilRepository(mayasaba::Storage& storage);
        ~SqliteCouncilRepository() override;

        SqliteCouncilRepository(SqliteCouncilRepository const&) = delete;
        SqliteCouncilRepository& operator=(SqliteCouncilRepository const&) = delete;

        std::uint64_t AllocateProjectPointOrdinal(std::string const& projectId) override;
        bool SaveDecisionPoint(DecisionPointRecord const& point, std::string& errorEn) override;
        std::optional<DecisionPointRecord> GetDecisionPoint(std::string const& decisionPointId) const override;
        std::optional<DecisionPointRecord> FindNonterminalByTriggerKey(std::string const& triggerKey) const override;
        std::vector<DecisionPointRecord> ListDecisionPoints(std::string const& projectId) const override;

        bool SaveRound(CouncilRoundRecord const& round, std::string& errorEn) override;
        std::optional<CouncilRoundRecord> GetRound(std::string const& roundId) const override;
        std::vector<CouncilRoundRecord> ListRoundsForPoint(std::string const& decisionPointId) const override;

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };

    // ------------------------------------------------------------------
    // CouncilEngine
    // ------------------------------------------------------------------

    class CouncilEngine final
    {
    public:
        explicit CouncilEngine(ICouncilRepository& repository);

        // Deterministic D1 role computation: i = (d + r - 1) mod 3 over
        // 0=Hermes, 1=KiloCode, 2=ClaudeCode.
        static RoleAssignment ComputeRoles(
            std::uint64_t projectPointOrdinal,
            std::uint32_t roundNumber);

        // Computes canonical D-04 trigger deduplication key.
        static std::optional<std::string> ComputeTriggerKey(CreateDecisionPointRequest const& req);

        // Fail-closed English prose check wrapping Storage's IsEnglishAgentProse
        // with registered domain/CLI technical tokens + caller-supplied tokens.
        static bool ValidateCouncilEnglishProse(
            std::string_view text,
            std::vector<std::string> const& allowedTechnicalTokens = {});

        // Creates a registered FULL council decision point + Round 1 (ALLOCATED).
        // Refuses non-material triggers; deduplicates active nonterminal points by key.
        CreateDecisionPointResult CreateCouncilPoint(CreateDecisionPointRequest const& req);

        // Begins proposal collection after verifying ALL THREE CLI sessions
        // are synchronized on the exact (approvedEpoch, contextDigest).
        RoundOperationResult BeginProposalCollection(
            std::string const& roundId,
            std::array<SessionBaselineProof, gateway::kCliCount> const& baselines);

        // Collects one independent proposal before peer disclosure.
        // Rejects conversational substitutes, non-English prose, wrong epoch/context,
        // or missing reaffirmation/revision link on round > 1 unchanged baseline.
        RoundOperationResult SubmitProposal(
            std::string const& roundId,
            CouncilProposalInput const& input);

        // Returns visible peer proposals ONLY after proposalsDisclosed == true.
        std::vector<FrozenPosition> GetDisclosedProposals(std::string const& roundId) const;

        // Freezes all 3 proposals and creates the 6 directed critique assignments.
        RoundOperationResult FreezeProposalsAndAssignCritiques(std::string const& roundId);

        // Submits one directed critique against an assigned frozen proposal/claim.
        // Rejects conversational peer reviews, ACK/hollow critiques, self-critiques,
        // non-English prose, and stale target/context.
        RoundOperationResult SubmitDirectedCritique(
            std::string const& roundId,
            CritiqueInput const& input,
            std::vector<EvidenceRecord> const& evidenceStore = {});

        // Closes critique collection only when all 6 distinct directed slots have
        // substantive completed critiques.
        RoundOperationResult CloseCritiques(std::string const& roundId);

        // Submits author's rebuttal and optional immutable predecessor-linked revision.
        RoundOperationResult SubmitRebuttal(
            std::string const& roundId,
            RebuttalInput const& input);

        // Closes rebuttals and moves to SYNTHESIZING.
        RoundOperationResult CloseRebuttals(std::string const& roundId);

        // Submits chair synthesis + C11 6-slot Claim-to-Critique Coverage Matrix.
        // Validates source-to-disposition integrity (refuses misquotation) and
        // invalidates any prior synthesis reviews on digest change.
        RoundOperationResult SubmitSynthesis(
            std::string const& roundId,
            SynthesisInput const& input,
            std::vector<EvidenceRecord> const& evidenceStore = {});

        // Submits a non-chair peer synthesis review matching the exact
        // synthesisDigest and coverageDigest. Rejects chair self-review,
        // conversational review, and stale digests.
        RoundOperationResult SubmitSynthesisReview(
            std::string const& roundId,
            SynthesisReviewInput const& input);

        // Evaluates C11 evidence/quality gates and the 10-row D-03 termination
        // precedence table in strict priority order.
        // Never binds a decision; emits CandidateDecisionOutcome when eligible.
        RoundSealResult SealCouncilRound(
            std::string const& roundId,
            RoundSealEvaluationInput const& evalInput);

        // Rebaselines an existing decision point after a material context/epoch change:
        // opens a fresh numbered round (if within the 5-round cap) requiring fresh
        // blind proposals, incomparable to earlier rounds, without resetting the cap.
        RoundOperationResult RebaselinePointForMaterialChange(
            std::string const& decisionPointId,
            std::uint64_t newApprovedEpoch,
            std::string const& newContextDigest);

        RoundOperationResult PauseRound(std::string const& roundId, std::string const& reasonEn);
        RoundOperationResult ResumeRound(std::string const& roundId);

        std::optional<DecisionPointRecord> GetDecisionPoint(std::string const& decisionPointId) const;
        std::optional<CouncilRoundRecord> GetRound(std::string const& roundId) const;
        std::vector<CouncilRoundRecord> ListRoundsForPoint(std::string const& decisionPointId) const;

    private:
        ICouncilRepository& repo_;
        mutable std::mutex mutex_;

        static ComputedEvidenceGrade GradeClaim(
            ClaimInput const& claim,
            std::vector<EvidenceRecord> const& evidenceStore);

        static std::optional<std::string> ComputePositionDigest(FrozenPosition const& pos);
        static std::optional<std::string> ComputeComparablePositionDigest(
            std::vector<FrozenPosition> const& positions,
            std::vector<PositionRevision> const& revisions);
        static std::optional<std::string> ComputeCoverageDigest(
            std::vector<DirectedCritiqueCoverage> const& matrix);
        static std::optional<std::string> ComputeSynthesisDigest(SynthesisRecord const& syn);

        static DecisionEvaluationMatrix BuildEvaluationMatrix(CouncilRoundRecord const& round);
        static EscalationPacket BuildEscalationPacket(
            DecisionPointRecord const& point,
            CouncilRoundRecord const& round,
            std::vector<std::string> const& optionIds,
            std::vector<std::string> const& tradeoffIds,
            std::vector<std::string> const& evidenceIds);
        static bool IsHollowOrAckCritique(CritiqueInput const& input);
    };
}
