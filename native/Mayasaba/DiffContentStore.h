#pragma once
// UXE-03 durable diff-content owner.
//
// This is the layer that keeps the exact baseline and proposed bytes a
// publication was authorized against, so the native diff inspector can show
// what actually changed instead of re-reading the workspace, which may have
// moved on. It is a read-only evidence owner: it never authorizes, publishes,
// reverts or edits a workspace file.
//
// Storage shape:
//   - SQLite (Storage) owns the authoritative metadata: one immutable
//     reference per (publication, path, role) and one row per content-addressed
//     blob, plus the policy and capture-intent records.
//   - The bytes are managed blobs under the Storage-managed attachment tree,
//     addressed by the SHA-256 of their plaintext. They are compressed and then
//     encrypted at rest with DPAPI in the current user's scope, and the
//     directory is restricted to that user.
//
// Guarantees:
//   - Identity is the plaintext hash. Within one project the same bytes are
//     stored once; two projects never share a blob path or a decryption scope.
//   - Every read re-verifies the digest of the decrypted bytes. A mismatch is
//     reported as INTEGRITY_FAILED and no bytes are returned.
//   - Capture is fenced by a durable operation record: an interrupted capture
//     is marked UNKNOWN at the next open and can be retried with the same
//     identity, because blobs are content-addressed and references immutable.
//   - Retention follows one of three project policies. Bounded durable and
//     temporary content can expire; content that a pending approval, active
//     publication, unresolved recovery or current acceptance evidence needs is
//     never reclaimed, whatever the storage pressure.

#include "Storage.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace mayasaba::diffcontent
{
    enum class DiffRetentionPolicy
    {
        BoundedDurable = 0,   // keep for the bounded durable window, then reclaim
        TemporaryInspection,  // keep only for a short inspection window
        MetadataOnly,         // never store bytes; record what changed and its hashes
    };
    char const* DiffRetentionPolicyText(DiffRetentionPolicy policy) noexcept;
    bool ParseDiffRetentionPolicy(std::string const& text, DiffRetentionPolicy& out) noexcept;

    enum class DiffReferenceRole
    {
        Baseline = 0,
        Proposed,
    };
    char const* DiffReferenceRoleText(DiffReferenceRole role) noexcept;
    char const* DiffReferenceRoleText(std::string const& role) noexcept;

    // The content states of the native inspector contract
    // (NativeDiffProjection.h). Kept as its own type here so this owner does not
    // depend on the UI layer; the text spellings are identical and are the
    // contract between them.
    enum class DiffContentStatus
    {
        Available = 0,
        Temporary,
        MetadataOnly,
        SensitiveExcluded,
        BinaryUnsupported,
        SizeLimit,
        Expired,
        Missing,
        IntegrityFailed,
    };
    char const* DiffContentStatusText(DiffContentStatus status) noexcept;

    struct DiffContentLimits
    {
        // Zero means "no limit", which is only used by tests that exercise one
        // bound at a time. The product defaults are the class constants.
        std::uint64_t maxFileBytes{0};
        std::uint64_t maxPublicationBytes{0};
        std::uint64_t maxProjectBytes{0};
        std::uint64_t maxGlobalBytes{0};
    };

    struct DiffFileInput
    {
        std::string relativePath;                // canonical project-relative path
        std::optional<std::string> baselineBytes; // absent when the file is added
        std::optional<std::string> proposedBytes; // absent when the file is deleted
        std::string baselineSha256;              // expected; verified when supplied
        std::string proposedSha256;
        std::string baselineIdentity;            // Win32 file identity observed at baseline
        std::string proposedIdentity;
        std::string baselineRevision;            // revision identity recorded by the boundary
        std::string proposedRevision;
    };

    struct DiffCaptureRequest
    {
        std::string operationId;   // stable capture identity; derived when empty
        std::string publicationId;
        std::string projectId;
        std::string taskId;
        std::string attemptId;
        std::string cliId;         // originating CLI; empty when the controller captured

        // Used only when the project has no stored policy yet. The project's
        // stored policy is authoritative once it exists.
        DiffRetentionPolicy policy{DiffRetentionPolicy::BoundedDurable};

        std::vector<DiffFileInput> files;
        DiffContentLimits limits{};

        // Protection is bound at capture from the state that required the
        // content: a pending approval, an active publication, unresolved
        // recovery or current acceptance evidence. Protected references are
        // never reclaimed.
        bool pendingApproval{false};
        bool activePublication{false};
        bool unresolvedRecovery{false};
        bool acceptanceEvidence{false};

        // Capture time in `YYYY-MM-DDTHH:MM:SS.mmmZ`; the current time when
        // empty. Supplied so expiry can be exercised deterministically.
        std::string capturedAtUtc;
    };

    struct DiffCaptureFileOutcome
    {
        std::string relativePath;
        DiffContentStatus baselineStatus{DiffContentStatus::Missing};
        DiffContentStatus proposedStatus{DiffContentStatus::Missing};
        bool baselineDeduplicated{false};
        bool proposedDeduplicated{false};
        std::string limitationEn;
    };

    struct DiffCaptureOutcome
    {
        bool committed{false};
        bool alreadyCommitted{false};
        std::string operationId;
        std::string publicationId;
        std::string reasonEn;
        std::vector<DiffCaptureFileOutcome> files;
        std::uint64_t storedBytes{0};
        std::uint64_t deduplicatedBytes{0};
    };

    struct DiffContentBytes
    {
        DiffContentStatus status{DiffContentStatus::Missing};
        std::string limitationEn;
        std::optional<std::string> bytes;
        std::string contentHash;
    };

    struct DiffInspectionEntry
    {
        std::string refId;
        std::string publicationId;
        std::string relativePath;
        std::string role;
        std::string contentHash;
        std::string retentionClass;
        std::string state;
        std::string limitationEn;
        std::string storedPath;
        std::uint64_t contentSize{0};
        bool protectedContent{false};
        bool contentPresent{false};
    };

    struct DiffInspection
    {
        std::string projectId;
        std::string publicationId;
        std::string policyText;
        std::vector<DiffInspectionEntry> entries;
        std::string messageEn;
    };

    struct DiffReclaimOutcome
    {
        bool dryRun{false};
        bool overProjectLimit{false};
        std::uint64_t removedBlobs{0};
        std::uint64_t removedBytes{0};
        std::uint64_t retainedBlobs{0};
        std::string reasonEn;
    };

    struct DiffMigrationOutcome
    {
        std::uint64_t migrated{0};
        std::uint64_t alreadyMigrated{0};
        std::uint64_t failed{0};
        std::string reasonEn;
    };

    class DiffContentStore final
    {
    public:
        // Product bounds, aligned with the existing storage contracts: the
        // attachment submission limit is 100 MiB per file and 500 MiB in all,
        // and the default store ceiling is 10 GiB, so diff content can never
        // claim the whole store.
        static constexpr std::uint64_t kMaxFileBytes = 100ull * 1024 * 1024;
        static constexpr std::uint64_t kMaxPublicationBytes = 500ull * 1024 * 1024;
        static constexpr std::uint64_t kMaxProjectBytes = 1024ull * 1024 * 1024;
        static constexpr std::uint64_t kMaxGlobalBytes = 4096ull * 1024 * 1024;
        static constexpr std::uint64_t kDurableRetentionDays = 30;
        static constexpr std::uint64_t kTemporaryRetentionHours = 24;

        static DiffContentLimits DefaultLimits();

        // Managed root under the Storage-managed attachment tree, so the
        // existing capacity ledger, scope scan and cleanup fencing account for
        // these bytes without a second storage authority.
        static std::filesystem::path BlobRoot(Storage& storage, std::string const& projectId);
        static std::filesystem::path BlobPath(Storage& storage, std::string const& projectId,
                                             std::string const& contentHash);

        static void SetProjectPolicy(Storage& storage, std::string const& projectId,
                                     DiffRetentionPolicy policy);
        static DiffRetentionPolicy ProjectPolicy(Storage& storage, std::string const& projectId);

        // Captures exact bytes. Call at the authorized proposal/publication
        // boundary, before staging cleanup: this reads the supplied bytes and
        // never re-reads a workspace afterwards.
        static DiffCaptureOutcome Capture(Storage& storage, DiffCaptureRequest const& request);

        // Reads one reference, re-verifying the plaintext digest. Never
        // reconstructs content from the current workspace.
        static DiffContentBytes Read(Storage& storage, std::string const& refId);

        // Fallback retrieval from a caller-supplied root (staging or a verified
        // version-controlled checkout). Only an exact hash and size match is
        // accepted, only when the project policy permits content, and the
        // result is reported as TEMPORARY because it is not a durable copy.
        static DiffContentBytes ReadFromFallback(Storage& storage, std::string const& refId,
                                                 std::filesystem::path const& fallbackRoot);

        static DiffInspection Inspect(Storage& storage, std::string const& projectId,
                                      std::string const& publicationId);

        // Reclaims expired, unprotected blobs. Protected content is never
        // removed; `limits` is only used to report storage pressure.
        static DiffReclaimOutcome Reclaim(Storage& storage, std::string const& projectId, bool dryRun,
                                         DiffContentLimits limits = {});

        // Historical hash-only publications become metadata-only references.
        // Exact content is never invented; a later verified capture supersedes
        // the marker.
        static DiffMigrationOutcome MigrateHistoricalPublications(Storage& storage,
                                                                  std::string const& projectId);

        static bool IsSensitivePath(std::string const& relativePath);
        static bool LooksBinary(std::string const& bytes);
        static bool IsValidProjectId(std::string const& projectId);
        static bool IsValidContentHash(std::string const& contentHash);
    };
}
