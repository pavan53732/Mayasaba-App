#pragma once
// Workspace Manager — Concurrent Edit Conflict Detection & Journaled Publication
// (Layer 8; AGENTS.md §8–9, C08).
//
// Invariants:
//   - Agents work in isolated staging workspaces; canonical project root is never
//     shared as a concurrent scratch directory.
//   - Before publication, canonical targets are re-checked against pre-task
//     baseline SHA-256, existence, file identity, and modification timestamp.
//     Any concurrent user edit halts publication with ConflictDetected and
//     preserves both the user's file and the staged candidate untouched.
//   - Publication writes durable journal intent (INTENDED -> INTEGRATION_VERIFIED
//     -> COMMITTING -> VERIFIED -> PUBLISHED / ROLLED_BACK / INTERRUPTED_UNKNOWN)
//     before mutating canonical root, stages SHA-256-verified backups, performs
//     same-volume temp writes with flush+replace, and verifies post-publication
//     bytes and SHA-256 digests on disk.
//   - RecoverInterruptedPublication reconciles durable journal state against
//     actual disk state and cleanly rolls back or resumes without destroying
//     user edits.

#include "EvidenceEngine.h"
#include "ValidationRepairEngine.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace mayasaba::publication
{
    enum class JournalState
    {
        Intended = 0,
        IntegrationVerified,
        Committing,
        Verified,
        Published,
        RolledBack,
        InterruptedUnknown,
        ConflictDetected,
    };

    char const* JournalStateText(JournalState state) noexcept;

    enum class FileOpState
    {
        Pending = 0,
        BackedUp,
        Written,
        Verified,
        RolledBack,
    };

    char const* FileOpStateText(FileOpState state) noexcept;

    enum class PublicationDisposition
    {
        Published = 0,
        ConflictDetected,
        ValidationBlocked,
        RolledBack,
        InterruptedUnknown,
        Failed,
    };

    char const* PublicationDispositionText(PublicationDisposition disposition) noexcept;

    enum class ConflictReason
    {
        None = 0,
        CreatedConcurrently,
        DeletedConcurrently,
        ContentHashMismatch,
        FileIdentityChanged,
        TimestampChanged,
        UnsafeTargetPath,
        ReadError,
    };

    char const* ConflictReasonText(ConflictReason reason) noexcept;

    enum class RecoveryMode
    {
        RollbackToBaseline = 0,
        ResumeOrRollback,
    };

    enum class FaultInjectionPoint
    {
        None = 0,
        AfterIntended,
        AfterIntegrationVerified,
        AfterBackupsBeforeFirstWrite,
        MidCommitAfterFirstFileWrite,
        BeforePostVerification,
        BeforeMarkingPublished,
    };

    struct BaselineFileState
    {
        std::string relativePath;
        bool existed{ false };
        std::string sha256;
        std::uint64_t byteSize{ 0 };
        std::int64_t lastWriteTimeTicks{ 0 };
        std::string fileIdentity;
    };

    struct BaselineSnapshot
    {
        std::string baselineId;
        std::string projectId;
        std::string taskId;
        std::string capturedAtUtc;
        std::string canonicalRoot;
        std::vector<BaselineFileState> files;
    };

    struct FileConflict
    {
        std::string relativePath;
        ConflictReason reason{ ConflictReason::None };
        std::string baselineSha256;
        std::string currentSha256;
        std::string candidateSha256;
        std::string baselineIdentity;
        std::string currentIdentity;
        std::int64_t baselineMtimeTicks{ 0 };
        std::int64_t currentMtimeTicks{ 0 };
        std::string canonicalTargetPath;
        std::string stagedCandidatePath;
        std::string diagnosticEn;
    };

    struct JournalFileEntry
    {
        std::string relativePath;
        bool baselineExisted{ false };
        std::string baselineSha256;
        std::uint64_t baselineByteSize{ 0 };
        std::int64_t baselineMtimeTicks{ 0 };
        std::string baselineIdentity;
        std::string candidateSha256;
        std::uint64_t candidateByteSize{ 0 };
        std::string backupFilePath;
        FileOpState opState{ FileOpState::Pending };
    };

    struct PublicationJournalRecord
    {
        std::string publicationId;
        std::string projectId;
        std::string taskId;
        std::string attemptId;
        std::uint64_t fencingVersion{ 0 };
        std::string canonicalRoot;
        std::string stagedRoot;
        std::string journalDirectory;
        std::string createdAtUtc;
        std::string updatedAtUtc;
        std::string publishedAtUtc;
        JournalState state{ JournalState::Intended };
        std::vector<JournalFileEntry> files;
        std::string diagnosticEn;
    };

    struct PublishedArtifactCardItem
    {
        std::string relativePath;
        std::string sha256;
        std::uint64_t byteSize{ 0 };
        bool verifiedPostPublication{ false };
    };

    struct CriterionVerdictSummary
    {
        std::string criterionId;
        std::string oracleClassText;
        std::string verdictText;
        bool blocking{ true };
        std::string diagnosticEn;
    };

    struct DeliverySummary
    {
        std::string cardTitleEn;
        std::string summaryEn;
        PublicationDisposition disposition{ PublicationDisposition::Failed };
        std::string publicationId;
        std::string projectId;
        std::string taskId;
        std::string attemptId;
        std::string publishedAtUtc;
        std::vector<PublishedArtifactCardItem> artifacts;
        std::vector<CriterionVerdictSummary> validationVerdicts;
        std::vector<FileConflict> conflicts;
        std::string detailsJson; // Canonical mayasaba-jcs-1 inspectable payload
    };

    struct PublicationRequest
    {
        std::string publicationId; // Auto-assigned UUID if empty
        std::string projectId;
        std::string taskId;
        std::string attemptId;
        std::uint64_t fencingVersion{ 0 };
        std::filesystem::path canonicalRoot;
        std::filesystem::path stagedRoot;
        std::filesystem::path journalRoot;
        BaselineSnapshot baseline;
        std::vector<std::string> candidateRelativePaths;
        validation::AcceptanceEvidenceMatrix validationMatrix;
        bool strictMtimeCheck{ false };
        FaultInjectionPoint faultInjection{ FaultInjectionPoint::None };
    };

    struct PublicationResult
    {
        PublicationDisposition disposition{ PublicationDisposition::Failed };
        PublicationJournalRecord journal;
        std::vector<FileConflict> conflicts;
        DeliverySummary deliverySummary;
        std::string diagnosticEn;

        bool published() const noexcept { return disposition == PublicationDisposition::Published; }
    };

    class PublicationJournal
    {
    public:
        // Captures pre-task baseline state (existence, SHA-256, byteSize, mtime, Win32 FileId)
        // for all targetRelativePaths in canonicalRoot.
        static BaselineSnapshot CaptureBaseline(std::string const& projectId,
                                                std::string const& taskId,
                                                std::filesystem::path const& canonicalRoot,
                                                std::vector<std::string> const& targetRelativePaths);

        // Checks current canonicalRoot targets against baseline (and staged candidate hashes
        // for conflict reporting) without modifying any file.
        static std::vector<FileConflict> DetectConcurrentEdits(
            BaselineSnapshot const& baseline,
            std::filesystem::path const& canonicalRoot,
            std::filesystem::path const& stagedRoot,
            std::vector<std::string> const& targetRelativePaths,
            bool strictMtimeCheck = false);

        // Executes durable journaled publication from stagedRoot to canonicalRoot.
        // Refuses publication if validationMatrix did not pass all blocking checks, or
        // if any concurrent user edit is detected. Verifies published bytes post-publication.
        static PublicationResult PublishWithJournal(PublicationRequest const& request);

        // Loads an interrupted/pending publication journal from journalDirectory and
        // reconciles against actual files on disk, rolling back safely to backups or
        // resuming verified writes without destroying concurrent user edits.
        static PublicationResult RecoverInterruptedPublication(
            std::filesystem::path const& journalDirectory,
            RecoveryMode mode = RecoveryMode::RollbackToBaseline);

        // Reads a persisted journal.json from journalDirectory (for inspection/tests).
        static bool LoadJournalRecord(std::filesystem::path const& journalDirectory,
                                      PublicationJournalRecord& outRecord,
                                      std::string& errorEn);
    };
}
