#pragma once
// Repository Manifest (CB-12, Layer 8/11 boundary, WinUI-independent, pch-free).
//
// Builds a bounded, deterministic, reparse-safe inventory of a bound project
// root so all three CLIs (Hermes Agent, Kilo Code, Claude Code) receive the
// identical frozen RepositoryManifest digest and controller-recomputed coverage.
//
// Invariants (ARCHITECTURE.md §11, AGENTS.md §4.4, §9):
//   - Canonicalizes root and every traversed directory/file via
//     FILE_FLAG_OPEN_REPARSE_POINT and GetFinalPathNameByHandleW; rejects
//     reparse points, NTFS junctions, and symlinks fail-closed.
//   - Excludes build/VCS noise directories (.git, obj, bin, .vs, node_modules,
//     .staging, .mayasaba-journal) by default and enforces file-count, byte,
//     per-file-size, and depth bounds.
//   - Records per-file relative path, byte size, SHA-256, and FILE_ID_INFO
//     identity, then canonicalizes via mayasaba-jcs-1 to compute manifestDigest.
//   - Coverage is always controller-recomputed, never trusted from a caller.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace mayasaba::manifest
{
    // Per-file coverage states (ARCHITECTURE.md §11)
    enum class FileCoverageState
    {
        Inventoried = 0,
        ContentInspected,
        Analyzed,
        Excluded,
        Unreadable,
        Unsupported,
        TooLarge,
        Stale,
    };

    char const* FileCoverageStateText(FileCoverageState state) noexcept;

    // Overall manifest coverage status
    enum class ManifestCoverageStatus
    {
        Complete = 0,
        Partial,
        BoundedTruncated,
        Blocked,
    };

    char const* ManifestCoverageStatusText(ManifestCoverageStatus status) noexcept;

    struct ManifestLimits
    {
        std::size_t maxFiles{ 5000 };
        std::uint64_t maxTotalBytes{ 256ull << 20 }; // 256 MiB
        std::uint64_t maxFileBytes{ 16ull << 20 };   // 16 MiB
        std::size_t maxDepth{ 32 };
        bool rejectReparsePoints{ true };
        std::vector<std::string> excludedDirectoryNames{
            ".git", "obj", "bin", ".vs", "node_modules", ".staging", ".mayasaba-journal"
        };
    };

    struct RepositoryManifestEntry
    {
        std::string relativePath; // Normalized forward-slash UTF-8
        std::uint64_t byteSize{ 0 };
        std::string sha256;       // Lowercase 64-hex SHA-256 when inspected
        std::string fileIdentity; // FILE_ID_INFO VolumeSerial:FileIdHex
        FileCoverageState coverageState{ FileCoverageState::Inventoried };
        std::string diagnosticEn;
    };

    struct FrozenCliManifestAssignment
    {
        std::string cliKey; // "hermes" | "kilo-code" | "claude-code"
        std::string projectId;
        std::uint64_t approvedEpoch{ 0 };
        std::string manifestDigest;
        ManifestCoverageStatus coverageStatus{ ManifestCoverageStatus::Blocked };
        std::string canonicalManifestJson;
    };

    struct RepositoryManifest
    {
        std::string projectId;
        std::uint64_t approvedEpoch{ 0 };
        std::string canonicalRootUtf8;
        bool rootValid{ false };
        ManifestCoverageStatus coverageStatus{ ManifestCoverageStatus::Blocked };
        std::vector<RepositoryManifestEntry> entries;
        std::vector<std::string> excludedDirectories;
        std::size_t reparsePointsRejected{ 0 };
        std::size_t unreadableCount{ 0 };
        std::size_t tooLargeCount{ 0 };
        std::uint64_t totalBytesHashed{ 0 };
        bool truncated{ false };
        std::string truncationReasonEn;
        std::string manifestJson;   // Canonical mayasaba-jcs-1 JSON
        std::string manifestDigest; // SHA-256 hex of manifestJson
        std::string diagnosticEn;

        bool isBlocked() const noexcept { return coverageStatus == ManifestCoverageStatus::Blocked; }
    };

    class RepositoryManifestBuilder
    {
    public:
        // Enumerates `projectRoot` safely under `limits`, computes per-file
        // SHA-256 and FILE_ID_INFO, builds canonical mayasaba-jcs-1 JSON, and
        // computes `manifestDigest` + controller-recomputed `coverageStatus`.
        static RepositoryManifest Build(
            std::string const& projectId,
            std::uint64_t approvedEpoch,
            std::filesystem::path const& projectRoot,
            ManifestLimits const& limits = ManifestLimits{});

        // Controller-recomputed coverage check over an existing manifest.
        // Verifies canonical digest integrity, reparse rejections, truncation,
        // and per-file coverage states fail-closed.
        static ManifestCoverageStatus RecomputeCoverage(
            RepositoryManifest const& manifest,
            std::string& reasonEn);

        // Produces identical frozen assignment packets for all three CLIs
        // ("hermes", "kilo-code", "claude-code") carrying the exact same
        // manifestDigest and canonicalManifestJson.
        static std::vector<FrozenCliManifestAssignment> FreezeAllThreeAssignments(
            RepositoryManifest const& manifest);
    };
}
