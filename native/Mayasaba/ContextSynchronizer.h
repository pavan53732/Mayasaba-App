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

#include <array>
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
        // COMPLETE | PARTIAL | UNKNOWN; empty means the caller makes no claim.
        // There is deliberately no COMPLETE default: coverage is derived from
        // validated manifest evidence at registration, and an unobserved source
        // set is never assumed complete. A non-empty claim can only narrow the
        // derived result, never widen it.
        std::string coverageResult;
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

    // Derived coverage of one snapshot's source manifest. The labels mean:
    // - UNKNOWN: there is no usable evidence to judge. The manifest or the
    //   omitted-dependency record is not valid JSON, the manifest is empty, or
    //   no reference identity can be verified for this snapshot.
    // - PARTIAL: there is evidence and it does not prove complete coverage.
    //   Dependencies were omitted; the manifest is not a non-empty list of
    //   known {id, kind} identities with unique, non-empty ids; it names no
    //   graph or no task contract; or it does not describe this snapshot's
    //   sources.
    // - COMPLETE: the manifest is a well-formed non-empty source list matching
    //   exactly the snapshot's reference identities as a set (array order is
    //   not identity), with no omitted dependency.
    // COMPLETE is a statement about the manifest and the snapshot's references,
    // not proof that the repository was fully inspected: real inspection
    // coverage requires a RepositoryManifest, which does not exist yet.
    // A stored coverage label is never proof on its own.
    struct SnapshotCoverage
    {
        std::string label{ "UNKNOWN" }; // COMPLETE | PARTIAL | UNKNOWN
        std::string reasonEn;
    };

    // Pure: no IO, no store access. Validates sourceManifestJson and
    // omittedDependenciesJson against the reference identities. When the record
    // carries graph/requirement/decision/task-contract fields they are used and
    // cross-checked against the digest-verified canonical payload; when it does
    // not (the SQLite projection repeats no such columns) the identities are
    // recovered from that payload. A record whose payload cannot be verified is
    // UNKNOWN, never assumed complete.
    SnapshotCoverage EvaluateSnapshotCoverage(PlanContextSnapshot const& snapshot);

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

    // ------------------------------------------------------------------
    // Nonce-bound plan application evidence
    //
    // A CLI's claim that it applied the approved plan is only evidence when it
    // answers a challenge this controller issued for that exact barrier, CLI and
    // session. The Context Synchronizer issues one single-use ApplicationNonce
    // (32 CSPRNG bytes, lowercase hex) bound to every identity the barrier is
    // made of. The nonce is durably persisted as ISSUED before the CLI runs and
    // is consumed at most once (ISSUED -> CONSUMED or EXPIRED). Presenting a
    // consumed nonce again is a replay that links to the original receipt and
    // never produces a second APPLIED receipt.
    // ------------------------------------------------------------------

    struct ApplicationNonceRequest
    {
        std::string barrierId;
        std::string projectId;
        std::string requestId;
        std::string cliKey; // "hermes" | "kilo-code" | "claude-code"
        std::string sessionId;
        std::uint64_t approvedEpoch{ 0 };
        std::uint64_t graphRevision{ 0 };
        std::string planDigest;
        std::string contextDigest;
        std::string snapshotDigest;
    };

    struct ApplicationNonce
    {
        std::string nonce;
        std::string barrierId;
        std::string projectId;
        std::string requestId;
        std::string cliKey;
        std::string sessionId;
        std::uint64_t approvedEpoch{ 0 };
        std::uint64_t graphRevision{ 0 };
        std::string planDigest;
        std::string contextDigest;
        std::string snapshotDigest;
        std::string state; // ISSUED | CONSUMED | EXPIRED
        std::string consumedReceiptId;
        std::string issuedAtUtc;
        std::string consumedAtUtc;
    };

    // Exactly what a CLI's response contained on the machine-readable line. A
    // caller fills this from the adapter's strict parse; it carries no authority
    // of its own and is verified field by field below.
    struct PlanApplicationEcho
    {
        bool sentinelPresent{ false };
        bool sentinelAmbiguous{ false };
        std::string nonce;
        std::string barrierId;
        std::string epoch;
        std::string graphRevision;
        std::string planDigest;
        std::string contextDigest;
        std::vector<std::string> missing;
        std::vector<std::string> rejected;
        std::string parseErrorEn;
    };

    struct PlanApplicationEvidenceSubmission
    {
        std::string expectedNonce; // the nonce this controller issued
        std::string barrierId;
        std::string projectId;
        std::string requestId;
        std::string cliKey;
        std::string sessionId;
        std::uint64_t approvedEpoch{ 0 };
        std::uint64_t graphRevision{ 0 };
        std::string planDigest;
        std::string contextDigest;
        std::string snapshotDigest;
        bool turnSucceeded{ false };
        PlanApplicationEcho echo;
        std::string appliedAtUtc;
    };

    struct ApplicationReceipt
    {
        std::string receiptId;
        std::string barrierId;
        std::string projectId;
        std::string requestId;
        std::string cliKey;
        std::string sessionId;
        std::uint64_t approvedEpoch{ 0 };
        std::uint64_t graphRevision{ 0 };
        std::string planDigest;
        std::string contextDigest;
        std::string snapshotDigest;
        std::string nonce;
        std::string receiptState; // APPLIED | ACK_ONLY | BLOCKED
        std::string observationMethod;
        std::string evidenceDigest;
        std::string failureReasonEn;
        std::string appliedAtUtc;
        std::string createdAtUtc;
    };

    struct ApplicationEvidenceStoreResult
    {
        bool ok{ false };
        bool duplicate{ false };
        bool replayed{ false };
        bool nonceAccepted{ false };
        std::string errorCode;
        std::string reasonEn;
        std::optional<ApplicationReceipt> receipt;
        std::optional<ApplicationNonce> nonce;
    };

    struct PlanApplicationEvidenceOutcome
    {
        bool ok{ false };
        bool applied{ false };
        bool duplicate{ false };
        bool replayed{ false };
        bool ackOnly{ false };
        std::string errorCode;
        std::string reasonEn;
        std::string receiptId;
        std::string receiptState;
        std::string evidenceDigest;
        std::string observationMethod;
    };

    // The exact baseline a receipt must still match to count toward the
    // all-three barrier. A receipt for an older epoch, graph, plan or context is
    // stale even though it is a genuine APPLIED record.
    struct ApplicationBarrierBaseline
    {
        std::string barrierId;
        std::uint64_t approvedEpoch{ 0 };
        std::uint64_t graphRevision{ 0 };
        std::string planDigest;
        std::string contextDigest;
        std::string snapshotDigest;
        std::array<std::string, 3> cliKeys{ "hermes", "kilo-code", "claude-code" };
        std::array<std::string, 3> sessionIds;
    };

    struct ApplicationBarrierQuery
    {
        bool queried{ true };
        bool allApplied{ false };
        // How many receipts exist for the barrier. Zero means no nonce-bound
        // evidence was ever recorded, so it cannot satisfy the barrier either.
        std::size_t receiptCount{ 0 };
        std::vector<std::string> missingOrStaleClis;
        std::string reasonEn;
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
    using ApplicationNonceResult = ContextResult<ApplicationNonce>;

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

        // Nonce-bound plan application evidence. The durable implementation owns
        // the single-use transition; a store must never let an ISSUED nonce be
        // consumed twice or a CONSUMED nonce return to ISSUED.
        virtual bool CreateApplicationNonce(
            ApplicationNonce const& nonce, std::string& errorEn) = 0;
        virtual std::optional<ApplicationNonce> LoadApplicationNonce(
            std::string const& nonce) const = 0;
        // Atomically verifies the nonce still matches `expected`, records the
        // receipt at most once, and consumes the nonce.
        virtual ApplicationEvidenceStoreResult RecordApplicationEvidence(
            ApplicationNonce const& expected, ApplicationReceipt const& receipt,
            std::string& errorEn) = 0;
        virtual std::vector<ApplicationReceipt> LoadApplicationReceipts(
            std::string const& barrierId) const = 0;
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
        // returns the existing record instead of creating a second one, unless
        // the caller's coverage claim or purpose differs from the stored
        // record's: then it is refused as CONTEXT_IDENTITY_CONFLICT rather
        // than silently merging two claims. The next context version is derived
        // from the owning records for the epoch.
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

        // ------------------------------------------------------------------
        // Nonce-bound plan application evidence
        // ------------------------------------------------------------------

        // 32 CSPRNG bytes from BCryptGenRandom, lowercase hex. Empty on failure,
        // which callers must treat as a refusal rather than a weak nonce.
        static std::string GenerateApplicationNonce();

        // Issues and durably persists a fresh ISSUED nonce. Any earlier ISSUED
        // nonce for the same (barrier, CLI, session) is expired by the store, so
        // only the newest challenge can be consumed.
        ApplicationNonceResult IssueApplicationNonce(ApplicationNonceRequest const& request);

        // The controller-side verification. It requires a successful terminal
        // turn, exactly one parsed sentinel, a nonce that is still ISSUED and
        // matches every bound field, echoed identifiers equal to the barrier
        // baseline, and empty missing/rejected lists. Any shortfall is recorded
        // as ACK_ONLY or BLOCKED with the exact reason and never as APPLIED.
        PlanApplicationEvidenceOutcome VerifyAndConsumeApplicationEvidence(
            PlanApplicationEvidenceSubmission const& submission);

        // Read-only: true only when each required CLI has a current APPLIED
        // receipt matching the whole baseline (including its session).
        ApplicationBarrierQuery QueryApplicationBarrier(
            ApplicationBarrierBaseline const& baseline) const;

    private:
        IContextSynchronizerStore& store_;
    };
}
