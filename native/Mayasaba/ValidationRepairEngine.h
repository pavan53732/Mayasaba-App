#pragma once
// Validation / Repair Engine (Layer 10): task-appropriate acceptance oracles,
// AcceptanceEvidenceMatrix materialization, English-only product prose gating,
// conflict assessment, and bounded hypothesis-driven repair (C08 #11 & #12).
//
// Invariants (AGENTS.md §2, §4.4, §5, §9; C08):
//   - SoftwareCode tasks may invoke ExecutionKernel build/test/E2E oracles;
//     DocumentReport and DataTransform tasks evaluate file/schema/content/English
//     oracles without falsely requiring a software build gate.
//   - Completion requires all applicable blocking criteria to be PASS (or
//     controller-verified NOT_APPLICABLE) with zero unresolved conflicts or
//     disagreements.
//   - Bounded repair requires a falsifiable hypothesis per attempt, reruns both
//     failed and regression checks, refuses to blindly rewrite source on
//     toolchain/policy faults, and stops on repeated identical failure signatures
//     or budget exhaustion.

#include "EvidenceEngine.h"
#include "ExecutionKernel.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mayasaba::validation
{
    enum class WorkKind
    {
        SoftwareCode = 0,
        DocumentReport,
        DataTransform,
    };

    char const* WorkKindText(WorkKind kind) noexcept;

    // Authoritative state machine #11 (C08)
    enum class ValidationState
    {
        Pending = 0,
        Running,
        Pass,
        Fail,
        Inconclusive,
        Blocked,
        NotApplicable,
        Stale,
    };

    char const* ValidationStateText(ValidationState state) noexcept;

    // Closed five-verdict set (§9)
    enum class CriterionVerdict
    {
        Pass = 0,
        Fail,
        Inconclusive,
        Blocked,
        NotApplicable,
    };

    char const* CriterionVerdictText(CriterionVerdict verdict) noexcept;

    enum class OracleClass
    {
        ArtifactIntegrity = 0,
        DocumentStructure,
        DataSchemaIntegrity,
        EnglishProseOnly,
        CitationVerification,
        BuildCompile,
        UnitIntegrationTest,
        RuntimeE2E,
        CustomDeterministic,
    };

    char const* OracleClassText(OracleClass oracleClass) noexcept;

    // Diagnostic classification (§9)
    enum class FailureClass
    {
        None = 0,
        CodeOrTest,
        IntegrationConflict,
        StaleContext,
        DependencyOrToolchain,
        CliOrProvider,
        PolicyOrScope,
        ExternalEnvironment,
        EnglishPolicyViolation,
        Unknown,
    };

    char const* FailureClassText(FailureClass failureClass) noexcept;

    // Authoritative state machine #12 (C08)
    enum class RepairState
    {
        Diagnosed = 0,
        Planned,
        Authorized,
        Running,
        Revalidating,
        Succeeded,
        Failed,
        Blocked,
        Cancelled,
    };

    char const* RepairStateText(RepairState state) noexcept;

    struct CommandOracleSpec
    {
        std::wstring executablePath;
        std::wstring arguments;
        std::wstring workingDirectory; // Empty => workspaceRoot
        std::string standardInput;
        std::chrono::milliseconds timeout{ 15000 };
        std::size_t maxCaptureBytes{ 64u << 10 };
        std::uint32_t expectedExitCode{ 0 };
        std::string requiredStdoutSubstring;
        std::string forbiddenStdoutSubstring;
    };

    struct DocumentOracleSpec
    {
        bool requireNonEmpty{ true };
        bool requireValidUtf8NoBom{ true };
        bool requireEnglishOnly{ true };
        std::size_t minWordCount{ 0 };
        std::vector<std::string> requiredHeadings;
        std::vector<std::string> requiredSubstrings;
        std::vector<std::string> forbiddenSubstrings;
        std::vector<std::string> allowedTechnicalTokens;
    };

    struct DataOracleSpec
    {
        std::string format{ "JSON" }; // "JSON" or "CSV"
        bool requireCanonicalJson{ false };
        std::vector<std::string> requiredJsonKeys;
        std::vector<std::string> requiredCsvColumns;
        std::size_t minDataRows{ 0 };
        bool requireEnglishHeaders{ false };
    };

    struct ExecutionOutcomeSummary
    {
        bool launched{ false };
        std::uint32_t processId{ 0 };
        std::uint32_t exitCode{ 0 };
        bool exited{ false };
        bool timedOut{ false };
        std::int64_t elapsedMs{ 0 };
        std::string stdoutExcerpt;
        std::string stderrExcerpt;
    };

    struct OracleAdequacyReview
    {
        std::string criterionId;
        bool adequate{ false };
        std::string reasonEn;
        std::vector<std::string> coverageGaps;
    };

    struct CriterionCheckResult
    {
        std::string criterionId;
        std::string requirementId;
        OracleClass oracleClass{ OracleClass::ArtifactIntegrity };
        CriterionVerdict verdict{ CriterionVerdict::Inconclusive };
        ValidationState state{ ValidationState::Pending };
        bool blocking{ true };
        std::string evaluatedDigest;
        std::string observedAtUtc;
        FailureClass failureClass{ FailureClass::None };
        std::string failureSignature; // SHA-256 of normalized failing check + class + diagnostic
        std::string diagnosticEn;
        std::vector<std::string> evidenceRefs;
        std::optional<ExecutionOutcomeSummary> execution;
        OracleAdequacyReview adequacy;
    };

    struct ValidationCriterion
    {
        std::string criterionId;
        std::string requirementId;
        std::string descriptionEn;
        OracleClass oracleClass{ OracleClass::ArtifactIntegrity };
        WorkKind applicableWorkKind{ WorkKind::SoftwareCode };
        bool blocking{ true };
        std::vector<std::string> targetRelativePaths;
        std::optional<CommandOracleSpec> commandSpec;
        std::optional<DocumentOracleSpec> documentSpec;
        std::optional<DataOracleSpec> dataSpec;
        std::string notApplicableJustificationEn;
        std::function<CriterionCheckResult(std::filesystem::path const&, evidence::EvidenceManifest const&)> customOracle;
    };

    struct AcceptanceConflictAssessment
    {
        bool hasConflict{ false };
        std::vector<std::string> conflictingCriterionIds;
        std::string reasonEn;
    };

    struct AcceptanceEvidenceMatrix
    {
        std::string matrixId;
        std::string projectId;
        std::string taskId;
        std::string attemptId;
        WorkKind workKind{ WorkKind::SoftwareCode };
        std::string manifestDigest;
        std::string createdAtUtc;
        std::vector<CriterionCheckResult> results;
        AcceptanceConflictAssessment conflicts;
        std::vector<std::string> unresolvedDisagreements;
        bool stale{ false };

        void invalidate(std::string const& reasonEn);
        bool allBlockingPassed() const noexcept;
        std::string englishSummaryEn() const;
    };

    struct FailureDiagnostic
    {
        std::string diagnosticId;
        std::string criterionId;
        FailureClass failureClass{ FailureClass::Unknown };
        std::string failureSignature;
        std::size_t firstFailingAttempt{ 0 };
        std::string baselineDigest;
        std::string observedRootCauseEn;
        std::string falsifiableHypothesisEn;
    };

    struct RepairHypothesis
    {
        std::string hypothesisId;
        std::string summaryEn;
        std::string expectedEffectEn;
        std::vector<std::string> targetRelativePaths;
        std::string strategyDigest; // SHA-256 of strategy + edits; empty => auto-hashed from summary+expectedEffect+targets
    };

    struct RepairProposalResult
    {
        bool proposed{ false };
        bool cancelled{ false };
        RepairHypothesis hypothesis;
        std::function<bool(std::filesystem::path const& workspaceRoot, std::string& errorEn)> applyEdits;
        std::string refusalReasonEn;
    };

    struct RepairPolicy
    {
        std::size_t maxRepairAttempts{ 3 };
        bool stopOnRepeatedSignature{ true };
        std::size_t maxIdenticalSignatures{ 1 }; // Set to 3 for CB-05 WorkflowCoordinator driver
        bool allowToolchainRepair{ false };
    };

    struct RepairAttemptRecord
    {
        std::size_t attemptNumber{ 0 };
        RepairState state{ RepairState::Diagnosed };
        FailureDiagnostic diagnostic;
        RepairHypothesis hypothesis;
        bool editsApplied{ false };
        AcceptanceEvidenceMatrix postRepairMatrix;
        bool improved{ false };
        std::size_t sameSignatureAttemptCount{ 0 };
        bool persisted{ false };
        std::string failureSignature;
        std::string summaryEn;
    };

    struct RepairLoopResult
    {
        RepairState finalState{ RepairState::Blocked };
        AcceptanceEvidenceMatrix finalMatrix;
        evidence::EvidenceManifest finalManifest;
        std::vector<RepairAttemptRecord> attempts;
        std::size_t attemptsExecuted{ 0 };
        std::string finalReasonEn;

        bool succeeded() const noexcept { return finalState == RepairState::Succeeded; }
    };

    using RepairProposalCallback = std::function<RepairProposalResult(
        FailureDiagnostic const& diagnostic,
        std::size_t attemptNumber,
        std::vector<RepairAttemptRecord> const& history)>;

    using RepairAttemptPersistCallback = std::function<bool(
        RepairAttemptRecord const& record,
        std::string& errorEn)>;

    class ValidationRepairEngine
    {
    public:
        // Fail-closed English-only prose gate for agent/report deliverables.
        // Rejects empty text, UTF-8 BOM, invalid UTF-8, non-Latin scripts/accents,
        // and unrecognized non-English prose words while allowing code identifiers
        // in backticks, URLs, paths, hashes, numbers, and allowedTechnicalTokens.
        static bool CheckEnglishProseOnly(std::string_view text,
                                          std::vector<std::string> const& allowedTechnicalTokens,
                                          std::string& diagnosticEn);

        // Checks whether a criterion's oracle is adequate and matches WorkKind.
        static OracleAdequacyReview ReviewOracleAdequacy(ValidationCriterion const& criterion,
                                                         WorkKind taskWorkKind);

        // Checks criteria set for mutually contradictory requirements over the same targets.
        static AcceptanceConflictAssessment AssessCriteriaConflicts(
            std::vector<ValidationCriterion> const& criteria);

        // Evaluates all criteria against workspaceRoot and manifest, returning an
        // AcceptanceEvidenceMatrix. Preserves any externalDisagreements visibly.
        static AcceptanceEvidenceMatrix EvaluateMatrix(
            std::string const& projectId,
            std::string const& taskId,
            std::string const& attemptId,
            WorkKind workKind,
            std::filesystem::path const& workspaceRoot,
            evidence::EvidenceManifest const& manifest,
            std::vector<ValidationCriterion> const& criteria,
            std::vector<std::string> const& externalDisagreements = {});

        // Evaluates a single ValidationCriterion deterministically.
        static CriterionCheckResult EvaluateCriterion(
            WorkKind taskWorkKind,
            std::filesystem::path const& workspaceRoot,
            evidence::EvidenceManifest const& manifest,
            ValidationCriterion const& criterion);

        // Runs bounded, hypothesis-driven repair cycles until all blocking criteria pass,
        // budget is exhausted, a non-repairable fault/conflict is encountered, or an
        // identical failure signature repeats without progress.
        // Optional `persistAttempt` is invoked after each attempt record is produced
        // (Diagnose -> Hypothesis -> Rerun failed + regression checks -> Persist).
        static RepairLoopResult RunBoundedRepairLoop(
            evidence::CollectionRequest const& collectionRequest,
            WorkKind workKind,
            std::vector<ValidationCriterion> const& criteria,
            RepairPolicy const& policy,
            RepairProposalCallback const& proposeRepair,
            std::vector<std::string> const& externalDisagreements = {},
            RepairAttemptPersistCallback const& persistAttempt = {});
    };
}
