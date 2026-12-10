#pragma once
// Workspace Manager (Layer 8): owns isolated per-task staging workspaces,
// real Windows path/reparse-point/sibling-escape validation, file baseline
// snapshots, diff/scope inspection, and guarded B6 publication to canonical root.
//
// Invariants:
// - Agents NEVER write concurrently or directly to the canonical project root.
// - All filesystem targets are canonicalized with GetFinalPathNameByHandleW and
//   inspected with FILE_FLAG_OPEN_REPARSE_POINT across every ancestor and leaf.
// - Reparse points, NTFS junctions, symlinks, '..' traversals, and sibling
//   prefix escapes (e.g. C:\proj2 vs C:\proj) are rejected fail-closed.
// - Publication requires PolicyEngine authorization, verified validation, and
//   baseline conflict-free checks via a per-file B6 PublicationJournal.

#include "PolicyEngine.h"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace mayasaba::workspace
{
    struct FileSnapshotEntry
    {
        std::wstring relativePath;
        std::string sha256;
        std::uint64_t byteLength{ 0 };
        std::uint64_t lastWriteTicks{ 0 };
        std::string windowsFileIdentity;
    };

    struct WorkspaceSnapshot
    {
        std::wstring rootCanonicalPath;
        std::map<std::wstring, FileSnapshotEntry> files; // keyed by normalized lowercase relativePath
        std::string manifestDigest;
    };

    struct PathValidationResult
    {
        bool valid{ false };
        policy::ErrorCode errorCode{ policy::ErrorCode::PathIdentityUnsafe };
        std::wstring canonicalBoundaryRoot;
        std::wstring canonicalTargetPath;
        std::wstring relativePath;
        std::string messageEn;
    };

    struct StagingDiffReport
    {
        bool valid{ false };
        bool hasOutOfScopeChanges{ false };
        policy::ErrorCode errorCode{ policy::ErrorCode::None };
        std::vector<std::wstring> addedFiles;
        std::vector<std::wstring> modifiedFiles;
        std::vector<std::wstring> deletedFiles;
        std::vector<std::wstring> outOfScopeFiles;
        std::string messageEn;
        std::optional<WorkspaceSnapshot> currentStagingSnapshot;
    };

    enum class JournalEntryStatus
    {
        Prepared = 0,
        EffectStarted,
        EffectObserved,
        Verified,
        Conflict,
        Unknown
    };

    enum class JournalOperationKind
    {
        Create = 0,
        Update,
        Delete
    };

    struct PublicationJournalEntry
    {
        std::wstring relativePath;
        JournalOperationKind operation{ JournalOperationKind::Update };
        JournalEntryStatus status{ JournalEntryStatus::Prepared };
        std::string beforeSha256;
        std::string intendedAfterSha256;
        std::string observedAfterSha256;
        std::uint64_t fencingVersion{ 0 };
        std::string diagnosticEn;
    };

    struct PublicationResult
    {
        bool succeeded{ false };
        policy::ErrorCode errorCode{ policy::ErrorCode::None };
        std::string messageEn;
        std::vector<PublicationJournalEntry> entries;
        // What the UXE-03 capture hook reported. Never a publication verdict.
        std::string diffCaptureDiagnosticEn;
    };

    struct WorkspaceRecord
    {
        std::string workspaceId;
        std::string projectId;
        std::string taskId;
        std::string attemptId;
        std::wstring canonicalProjectRoot;
        std::wstring stagingRoot;
        std::vector<std::wstring> allowedWriteScopeRelative;
        std::vector<std::wstring> forbiddenPathsRelative;
        WorkspaceSnapshot baselineSnapshot;
        bool active{ false };
    };

    class WorkspaceManager
    {
    public:
        WorkspaceManager() = default;

        // Validates and registers a canonical project root and a disjoint controller-owned
        // staging base directory on local fixed volumes without reparse points.
        PathValidationResult BindProjectRoot(
            std::string const& projectId,
            std::wstring const& canonicalProjectRoot,
            std::wstring const& stagingBaseRoot);

        // Real Windows containment validation:
        // - Rejects unsafe syntax, '..', UNC, ADS, reserved names.
        // - Walks every component from drive root / boundary root opening with
        //   FILE_FLAG_OPEN_REPARSE_POINT and rejects any FILE_ATTRIBUTE_REPARSE_POINT.
        // - Canonicalizes with GetFinalPathNameByHandleW and checks strict
        //   boundary-aware prefix containment (blocking sibling-prefix escapes).
        static PathValidationResult ValidateContainedPath(
            std::wstring const& boundaryRoot,
            std::wstring const& candidatePath,
            bool mustExist);

        // Validates a directory itself (fixed volume, no reparse points on any
        // component or ancestor, returns normalized GetFinalPathNameByHandleW path).
        static PathValidationResult ValidateDirectoryRoot(std::wstring const& directoryPath);

        // Computes a SHA-256 + Windows FileIdInfo + mtime baseline snapshot across
        // all regular files under rootDir, failing closed if any reparse point exists.
        static bool ComputeSnapshot(
            std::wstring const& rootDir,
            WorkspaceSnapshot& outSnapshot,
            std::string& outErrorEn);

        // Creates an isolated per-task staging workspace copied from canonical root.
        // Canonical project root is read-only during this operation and never mutated.
        bool CreateStagingWorkspace(
            std::string const& projectId,
            std::string const& taskId,
            std::string const& attemptId,
            std::vector<std::wstring> const& allowedWriteScopeRelative,
            std::vector<std::wstring> const& forbiddenPathsRelative,
            WorkspaceRecord& outRecord,
            std::string& outErrorEn);

        std::optional<WorkspaceRecord> GetWorkspace(std::string const& workspaceId) const;

        // Compares current staging state against baseline and verifies writeScope containment.
        StagingDiffReport InspectStagingDiff(std::string const& workspaceId) const;

        // Publishes verified in-scope staging modifications into canonical project root
        // through PolicyEngine authorization and a per-file B6 PublicationJournal.
        PublicationResult PublishStagingToRoot(
            std::string const& workspaceId,
            policy::PolicyStateSnapshot const& policyState,
            std::string const& leaseId,
            std::uint64_t fencingVersion,
            bool validationPassed,
            std::uint64_t nowActiveMs,
            std::uint64_t nowUtcMs);

        bool CleanupStagingWorkspace(std::string const& workspaceId, std::string& outErrorEn);

        // UXE-03 capture hook. Invoked at the authorized publication boundary,
        // after the staging diff is verified and before any canonical file is
        // mutated, so the exact baseline (canonical) and proposed (staging)
        // bytes are still readable. It returns a diagnostic (empty on success)
        // and never changes the publication decision.
        using DiffCaptureHook = std::function<std::string(WorkspaceRecord const&, StagingDiffReport const&)>;
        void SetDiffCaptureHook(DiffCaptureHook hook) { diffCaptureHook_ = std::move(hook); }

        // UXE-03 pre-cleanup guard. Invoked immediately before a staging
        // workspace would be removed. A non-empty refusal keeps the staging
        // workspace intact, so content that has not been captured yet cannot be
        // destroyed by cleanup.
        using StagingCleanupGuard = std::function<std::string(WorkspaceRecord const&)>;
        void SetStagingCleanupGuard(StagingCleanupGuard guard) { stagingCleanupGuard_ = std::move(guard); }

    private:
        struct ProjectBinding
        {
            std::string projectId;
            std::wstring canonicalRoot;
            std::wstring stagingBaseRoot;
        };

        std::map<std::string, ProjectBinding> bindings_;
        std::map<std::string, WorkspaceRecord> workspaces_;
        DiffCaptureHook diffCaptureHook_;
        StagingCleanupGuard stagingCleanupGuard_;
    };
}
