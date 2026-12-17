#pragma once
// Evidence Engine (Layer 11): deterministic artifact observation, byte hashing,
// provenance capture, verified citations, and canonical evidence manifests.
//
// Invariants (AGENTS.md §4.2, §9):
//   - EvidenceEngine never trusts caller-supplied or agent-claimed hashes: it
//     reads and hashes actual bytes on disk through Sha256HexFile.
//   - Duplicate evidence references are deduplicated deterministically.
//   - Relative paths are checked against traversal and Windows reparse points.
//   - Citations and summaries are strictly English provenance descriptions and
//     never reproduce unverified or non-English source prose.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mayasaba::evidence
{
    // Returns current UTC time formatted as schema-valid `YYYY-MM-DDTHH:MM:SS.mmmZ`.
    std::string CurrentUtcTimestampMs();

    // Escapes a UTF-8 string as a JSON string literal (including outer quotes).
    std::string JsonEscape(std::string_view input);

    // Converts a filesystem path to UTF-8 string safely.
    std::string PathToUtf8(std::filesystem::path const& path);

    // Converts UTF-8 string to std::filesystem::path safely.
    std::filesystem::path Utf8ToPath(std::string_view utf8);

    struct ArtifactProvenance
    {
        std::string projectId;
        std::string taskId;
        std::string attemptId;
        std::uint64_t fencingVersion{ 0 };
        std::string workspacePath;
        std::string relativePath;
        std::string observedUtc;
    };

    struct ArtifactEvidence
    {
        std::string evidenceId;
        ArtifactProvenance provenance;
        std::string sha256;
        std::uint64_t byteSize{ 0 };
        std::string fileIdentity; // VolumeSerial:FileIdHex when observed on NTFS/Win32
        std::string artifactKind; // MARKDOWN | JSON | CSV | SOURCE_CODE | TEXT | BINARY | MISSING
        bool isObserved{ false };
        std::string diagnosticEn;
    };

    struct CitationRecord
    {
        std::string citationId;
        std::string evidenceId;
        std::string relativePath;
        std::string sha256;
        std::size_t startLine{ 0 }; // 1-based inclusive; 0 if whole-artifact
        std::size_t endLine{ 0 };   // 1-based inclusive; 0 if whole-artifact
        bool verified{ false };
        std::string citationTextEn;
        std::string diagnosticEn;
    };

    struct EvidenceManifest
    {
        std::string manifestId;
        std::string projectId;
        std::string taskId;
        std::string attemptId;
        std::uint64_t fencingVersion{ 0 };
        std::string workspacePath;
        std::string createdAtUtc;
        std::vector<ArtifactEvidence> artifacts;
        std::vector<CitationRecord> citations;
        std::string manifestJson;   // Canonical mayasaba-jcs-1 JSON
        std::string manifestDigest; // SHA-256 hex of manifestJson
        std::string englishSummaryEn;

        bool allObserved() const noexcept;
        std::optional<ArtifactEvidence> findByRelativePath(std::string_view relPath) const;
    };

    enum class VerificationStatus
    {
        Verified = 0,
        Missing,
        SizeMismatch,
        DigestMismatch,
        ReadError,
        UnsafePathOrReparse,
    };

    char const* VerificationStatusText(VerificationStatus status) noexcept;

    struct EvidenceVerificationResult
    {
        VerificationStatus status{ VerificationStatus::ReadError };
        std::string observedSha256;
        std::uint64_t observedByteSize{ 0 };
        std::string diagnosticEn;

        bool ok() const noexcept { return status == VerificationStatus::Verified; }
    };

    struct CollectionRequest
    {
        std::string projectId;
        std::string taskId;
        std::string attemptId;
        std::uint64_t fencingVersion{ 0 };
        std::filesystem::path workspaceRoot;
        // If empty, enumerates all regular files under workspaceRoot excluding internal
        // directories (.git, .staging, .mayasaba-journal). Unreadable entries are
        // recorded as unobserved artifacts rather than omitted.
        std::vector<std::string> relativePaths;
    };

    class EvidenceEngine
    {
    public:
        // Validates and normalizes a workspace-relative path (forward slashes).
        // Rejects empty paths, absolute/UNC/drive paths, `.` / `..`, NUL, and reserved names.
        static bool ValidateRelativePath(std::string_view raw,
                                         std::string& normalizedOut,
                                         std::string& errorEn);

        // Checks workspaceRoot and every existing intermediate/target component for
        // reparse points or junctions, returning the resolved target path on success.
        static bool CheckSafeWorkspacePath(std::filesystem::path const& workspaceRoot,
                                           std::string_view normalizedRelPath,
                                           std::filesystem::path& resolvedOut,
                                           std::string& errorEn);

        // Observes one file in workspaceRoot, hashes exact bytes via Sha256HexFile,
        // captures Win32 file identity, and returns ArtifactEvidence.
        static ArtifactEvidence CollectWorkspaceFile(std::string const& projectId,
                                                     std::string const& taskId,
                                                     std::string const& attemptId,
                                                     std::uint64_t fencingVersion,
                                                     std::filesystem::path const& workspaceRoot,
                                                     std::string_view relativePath);

        // Collects artifacts per CollectionRequest, deduplicates, builds canonical
        // manifest JSON, and computes manifestDigest.
        // Entries the workspace enumeration cannot read are recorded as unobserved
        // artifacts with an English diagnostic, never skipped.
        static EvidenceManifest CollectManifest(CollectionRequest const& request,
                                                std::vector<CitationRecord> const& citations = {});

        // Builds a deterministic, deduplicated EvidenceManifest from observed artifacts.
        // Throws std::runtime_error when the manifest cannot be canonicalized as
        // mayasaba-jcs-1 or its SHA-256 cannot be computed: it never returns
        // non-canonical bytes or an empty digest.
        static EvidenceManifest BuildManifest(std::string const& projectId,
                                              std::string const& taskId,
                                              std::string const& attemptId,
                                              std::uint64_t fencingVersion,
                                              std::filesystem::path const& workspaceRoot,
                                              std::vector<ArtifactEvidence> artifacts,
                                              std::vector<CitationRecord> citations = {});

        // Verifies a 1-based line range citation against actual file bytes on disk.
        // Rejects out-of-range lines, digest mismatches, and absent expectedSubstring.
        static CitationRecord CreateLineCitation(std::filesystem::path const& workspaceRoot,
                                                   ArtifactEvidence const& evidence,
                                                   std::size_t startLine,
                                                   std::size_t endLine,
                                                   std::string_view expectedSubstring = {});

        // Re-reads filePath and verifies exact size and SHA-256 against expected evidence.
        static EvidenceVerificationResult VerifyEvidenceBytes(ArtifactEvidence const& expected,
                                                            std::filesystem::path const& filePath);
    };
}
