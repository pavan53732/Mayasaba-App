#pragma once
// Layer 6: Context Synchronizer (pch-free, WinUI-independent).
//
// Owns the context machine (#4) records and the all-three context readiness
// projection used by Synchronization Barrier #8:
// - building and registering immutable context snapshots with a context version
//   and a mayasaba-jcs-1 digest;
// - recording one verified application receipt per CLI session;
// - evaluating whether all three required CLIs applied the exact snapshot;
// - invalidating snapshots/applications when the approved epoch or plan changes.
//
// Persistence is delegated through IContextSynchronizerStore. The SQLite
// implementation in PlanSyncService.cpp delegates to the Storage context APIs
// (CreateContextSnapshot, LoadContextSnapshotByDigest, UpsertContextApplication,
// QueryContextBarrier, AllThreeContextApplied, InvalidateProjectContexts, ...).
// This class executes no SQL and performs no filesystem work.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mayasaba::plansync
{
    // One immutable execution-context identity. The digest is computed over the
    // canonical plan payload only; presentation/persistence fields below are not
    // part of that payload.
    struct PlanContextSnapshot
    {
        std::string snapshotId;
        std::string projectId;
        std::string requestId;
        std::uint64_t approvedEpoch{ 0 };
        std::uint64_t graphRevision{ 0 };
        std::uint64_t contextVersion{ 0 };
        std::string purpose{ "TURN" };
        std::string coverageResult{ "COMPLETE" }; // COMPLETE | PARTIAL | UNKNOWN
        std::string state{ "FROZEN" };            // FROZEN | DELIVERED | APPLIED | STALE | ...
        std::string graphDigest;
        std::vector<std::string> requirementIds;
        std::vector<std::string> decisionIds;
        std::vector<std::string> taskContractDigests;
        std::string canonicalPayload;
        std::string sourceManifestJson{ "[]" };
        std::string omittedDependenciesJson{ "[]" };
        std::string contextDigest;
        std::string errorMessage;
        std::string createdAtUtc;
        std::string updatedAtUtc;
    };

    // One CLI's verified application of a frozen context snapshot, as owned by the
    // Context Synchronizer. Mirrors Storage::ContextApplicationRecord without
    // making this header depend on Storage.
    struct PlanContextApplication
    {
        std::string applicationId;
        std::string snapshotId;
        std::string projectId;
        std::uint64_t approvedEpoch{ 0 };
        std::string contextDigest;
        std::string cliKey; // "hermes" | "kilo-code" | "claude-code"
        std::string sessionId;
        std::string state; // APPLIED | STALE | ...
        std::string envelopeId;
        std::string observationMethod;
        std::string errorMessage;
        std::string appliedAtUtc;
        std::string updatedAtUtc;
    };

    // Read-only projection of the owning Context Synchronizer barrier for one
    // (project, approved epoch, context digest) identity.
    struct ContextBarrierQuery
    {
        bool queried{ true }; // false when the owning query could not be evaluated
        bool allApplied{ false };
        bool snapshotFound{ false };
        bool snapshotValid{ false };
        bool completeCoverage{ false };
        std::string snapshotId;
        std::vector<std::string> missingOrStaleClis;
        std::string reasonEn;
    };

    struct ContextInvalidationResult
    {
        bool ok{ false };
        std::size_t snapshotsInvalidated{ 0 };
        std::string errorEn;
    };

    // Verified inputs for one CLI application. The synchronizer constructs the
    // owning record; callers do not supply an authority-bearing state.
    struct ContextApplicationRequest
    {
        std::string barrierId;
        std::string snapshotId;
        std::string projectId;
        std::uint64_t approvedEpoch{ 0 };
        std::string contextDigest;
        std::string cliKey; // "hermes" | "kilo-code" | "claude-code"
        std::string sessionId;
        std::string envelopeId;
        std::string observationMethod;
        std::string appliedAtUtc;
    };

    template <typename T>
    struct ContextResult
    {
        bool ok{ false };
        bool duplicate{ false };
        std::string errorCode;
        std::string messageEn;
        std::optional<T> value;
    };

    using ContextSnapshotRegistration = ContextResult<PlanContextSnapshot>;
    using ContextApplicationResult = ContextResult<PlanContextApplication>;

    // Persistence port for the Context Synchronizer's owning records. It is
    // implemented by the plan-sync repositories; the SQLite implementation is a
    // thin delegation to Storage and holds no context policy itself.
    class IContextSynchronizerStore
    {
    public:
        virtual ~IContextSynchronizerStore() = default;

        virtual bool CreateContextSnapshot(
            PlanContextSnapshot const& snapshot, std::string& errorEn) = 0;
        virtual std::optional<PlanContextSnapshot> LoadContextSnapshot(
            std::string const& snapshotId) const = 0;
        virtual std::optional<PlanContextSnapshot> LoadContextSnapshotByDigest(
            std::string const& projectId, std::uint64_t approvedEpoch,
            std::string const& contextDigest) const = 0;
        virtual std::vector<PlanContextSnapshot> LoadContextSnapshots(
            std::string const& projectId) const = 0;

        virtual bool SaveContextApplication(
            PlanContextApplication const& application, std::string& errorEn) = 0;
        virtual std::vector<PlanContextApplication> LoadContextApplicationsForSnapshot(
            std::string const& snapshotId) const = 0;

        virtual ContextBarrierQuery QueryContextBarrier(
            std::string const& projectId, std::uint64_t approvedEpoch,
            std::string const& contextDigest) const = 0;
        virtual bool AllThreeContextApplied(
            std::string const& projectId, std::uint64_t approvedEpoch,
            std::string const& contextDigest) const = 0;
        virtual ContextInvalidationResult InvalidateProjectContexts(
            std::string const& projectId, std::optional<std::uint64_t> approvedEpoch,
            std::string const& reason) = 0;
    };

    class ContextSynchronizer final
    {
    public:
        explicit ContextSynchronizer(IContextSynchronizerStore& store);

        // Computes the one canonical snapshot digest. There is no second
        // serialization: registration persists exactly the bytes hashed here.
        static std::optional<std::string> ComputeSnapshotDigest(
            PlanContextSnapshot const& snapshot);

        // Registers an immutable snapshot. The same (project, epoch, digest)
        // returns the existing record instead of creating a second one. The
        // next context version is derived from the owning records for the epoch.
        ContextSnapshotRegistration RegisterSnapshot(PlanContextSnapshot snapshot);

        // Records one CLI/session's verified application. Refuses when the
        // snapshot is absent, stale, or not the one addressed by the digest.
        ContextApplicationResult RecordApplication(
            ContextApplicationRequest const& request);

        // Read-only all-three evaluation. Any unevaluable or incomplete state
        // reports allApplied=false; it never defaults to ready.
        ContextBarrierQuery EvaluateBarrier(
            std::string const& projectId, std::uint64_t approvedEpoch,
            std::string const& contextDigest) const;
        bool AllThreeApplied(
            std::string const& projectId, std::uint64_t approvedEpoch,
            std::string const& contextDigest) const;

        // Invalidates the owning snapshots and applications for an epoch or, when
        // the epoch is absent, for the whole project.
        ContextInvalidationResult InvalidateForEpochOrPlanChange(
            std::string const& projectId, std::optional<std::uint64_t> approvedEpoch,
            std::string const& reasonEn);

        std::optional<PlanContextSnapshot> LoadSnapshot(
            std::string const& snapshotId) const;
        std::optional<PlanContextSnapshot> LoadSnapshotByDigest(
            std::string const& projectId, std::uint64_t approvedEpoch,
            std::string const& contextDigest) const;
        std::vector<PlanContextSnapshot> LoadSnapshots(
            std::string const& projectId) const;
        std::vector<PlanContextApplication> LoadApplications(
            std::string const& snapshotId) const;

    private:
        IContextSynchronizerStore& store_;
    };
}
