#pragma once
// Task / DAG Engine (Layer 7): owns task graphs, dependency readiness,
// writeScope disjointness checks, attempts, leases, and monotonic fencingVersions.
//
// Preserves C08 state machines #5 (Task) and #6 (Lease):
// - Validates acyclic DAG structure (TopologicalOrder / cycle rejection).
// - Enforces single active owner/lease per task.
// - Serializes tasks with overlapping writeScopes; admits disjoint tasks in parallel.
// - Rejects stale fencingVersion, expired, or revoked lease results fail-closed.
// - Coordinates with Handoff #9 holds without transferring leases across sessions.

#include "PolicyEngine.h"

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace mayasaba::tasks
{
    enum class TaskState
    {
        Proposed = 0,
        Authorized,
        WaitingDependency,
        Ready,
        Running,
        Verifying,
        Completed,
        Failed,
        Blocked,
        Cancelled,
        Invalidated
    };

    char const* TaskStateName(TaskState state) noexcept;

    enum class LeaseState
    {
        Unissued = 0,
        Requested,
        Active,
        Expiring,
        Expired,
        Revoking,
        Revoked,
        Released,
        Unknown,
        Blocked
    };

    char const* LeaseStateName(LeaseState state) noexcept;

    struct TaskContract
    {
        std::string taskId;
        std::string workRequestId;
        std::string projectId;
        std::uint64_t approvedEpoch{ 0 };
        std::uint64_t graphRevision{ 1 };
        std::string snapshotDigest;
        policy::CliId assignedCli{ policy::CliId::Unknown };
        std::vector<std::string> dependencies;
        std::vector<std::wstring> readScope;
        std::vector<std::wstring> writeScope;
        std::vector<std::wstring> forbiddenPaths;
        std::vector<std::string> allowedCapabilities;
        std::vector<std::string> blockingCriteriaIds;
        bool writeCapable{ true };
        std::uint64_t maxActiveDurationMs{ 3600000ULL };
    };

    struct TaskRecord
    {
        TaskContract contract;
        TaskState state{ TaskState::Proposed };
        std::uint64_t recordVersion{ 1 };
        std::uint64_t attemptSequence{ 0 };
        std::string activeAttemptId;
        std::string activeLeaseId;
        std::uint64_t minimumValidFencingVersion{ 1 };
        std::string lastErrorMessageEn;
    };

    struct LeaseRecord
    {
        std::string leaseId;
        std::string taskId;
        std::string attemptId;
        std::string projectId;
        std::uint64_t approvedEpoch{ 0 };
        policy::CliId assignedCli{ policy::CliId::Unknown };
        std::string sessionId;
        LeaseState state{ LeaseState::Requested };
        std::uint64_t fencingVersion{ 0 };
        std::uint64_t recordVersion{ 1 };
        std::uint64_t renewCount{ 0 };
        bool fenced{ false };
        std::uint64_t issuedAtActiveMs{ 0 };
        std::uint64_t expiresAtActiveMs{ 0 };
        std::uint64_t maxExpiresAtActiveMs{ 0 };
    };

    struct DagValidationResult
    {
        bool valid{ false };
        policy::ErrorCode errorCode{ policy::ErrorCode::None };
        std::vector<std::string> topologicalOrder;
        std::string messageEn;
    };

    struct LeaseAdmissionContext
    {
        std::string projectId;
        std::uint64_t currentApprovedEpoch{ 0 };
        std::uint64_t currentGraphRevision{ 0 };
        std::string currentSnapshotDigest;
        std::string sessionId;
        bool projectOpen{ false };
        bool startPermissionActive{ false };
        bool stopHold{ false };
        bool paused{ false };
        bool contextApplied{ false };
        bool barrierSatisfied{ false };
        bool confinementProven{ false };
        std::uint64_t nowActiveMs{ 0 };
        std::uint64_t leaseDurationMs{ 600000ULL };
    };

    struct CommandOutcome
    {
        bool ok{ false };
        policy::ErrorCode errorCode{ policy::ErrorCode::None };
        std::string messageEn;
        std::optional<LeaseRecord> lease;
    };

    struct SessionFenceSummary
    {
        std::size_t fencedLeaseCount{ 0 };
        std::vector<std::string> fencedLeaseIds;
        std::vector<std::string> affectedTaskIds;
        std::uint64_t newFenceFloor{ 0 };
    };

    class TaskDagEngine
    {
    public:
        TaskDagEngine() = default;

        // Task lifecycle commands (C08 #5).
        CommandOutcome CreateTask(TaskContract contract);
        CommandOutcome AuthorizeTask(std::string const& taskId, std::uint64_t expectedRecordVersion, std::uint64_t currentEpoch);
        CommandOutcome EvaluateTaskDependencies(std::string const& taskId);

        // DAG verification and topological ordering.
        DagValidationResult ValidateDag(std::string const& projectId) const;

        // Conservative write-scope overlap detection (case-insensitive Windows path prefixes).
        static bool WriteScopesConflict(TaskContract const& lhs, TaskContract const& rhs);

        // Handoff #9 / Stop scheduling hold controls.
        void SetSchedulingHold(std::string const& projectId, policy::CliId cliId, bool active);
        bool HasSchedulingHold(std::string const& projectId, policy::CliId cliId) const;

        // Lease admission (C08 #6): checks DAG readiness, holds, single owner,
        // writeScope disjointness with all active/unreconciled tasks, and assigns
        // a strictly monotonic fencingVersion.
        CommandOutcome RequestAndGrantLease(
            std::string const& taskId,
            LeaseAdmissionContext const& context);

        // Returns IDs of READY tasks whose dependencies are complete and whose
        // writeScopes are disjoint from currently running tasks and each other.
        std::vector<std::string> SelectParallelEligibleTasks(std::string const& projectId) const;

        CommandOutcome RenewLease(
            std::string const& leaseId,
            std::uint64_t expectedRecordVersion,
            std::uint64_t nowActiveMs,
            std::uint64_t extensionMs);

        CommandOutcome BeginLeaseExpiry(std::string const& leaseId, std::uint64_t nowActiveMs);
        CommandOutcome ConfirmLeaseExpired(std::string const& leaseId, bool effectsCeased);

        CommandOutcome RevokeLease(std::string const& leaseId, std::string const& reasonEn, bool effectsCeasedImmediately);
        CommandOutcome ConfirmLeaseRevoked(std::string const& leaseId, bool effectsCeased);

        // Fences all active/expiring/requested leases held by a source CLI session (for Handoff #9).
        SessionFenceSummary FenceLeasesForSession(
            std::string const& projectId,
            policy::CliId cliId,
            std::string const& sessionId,
            std::string const& reasonEn);

        // Fail-closed attempt result submission: rejects stale fencingVersion,
        // revoked/expired leases, epoch mismatches, or non-matching attempt IDs.
        CommandOutcome SubmitAttemptResult(
            std::string const& taskId,
            std::string const& attemptId,
            std::string const& leaseId,
            std::uint64_t fencingVersion,
            std::uint64_t expectedEpoch,
            std::uint64_t nowActiveMs,
            bool attemptSucceeded,
            bool blockingCriteriaPassed,
            std::string const& diagnosticEn);

        CommandOutcome CancelTask(std::string const& taskId, std::uint64_t expectedRecordVersion, bool effectsCeased);
        CommandOutcome BlockTask(std::string const& taskId, std::uint64_t expectedRecordVersion, std::string const& reasonEn);

        // Synchronizes an already-admitted durable lease from Storage into the
        // in-memory TaskDagEngine projection without originating a second lease.
        void SyncAdmittedLease(LeaseRecord const& lease);

        std::optional<TaskRecord> GetTask(std::string const& taskId) const;
        std::optional<LeaseRecord> GetLease(std::string const& leaseId) const;
        std::uint64_t CurrentFenceWatermark() const noexcept { return nextFencingVersion_; }

        // Builds an authoritative LeasePolicySnapshot for PolicyEngine::Evaluate.
        std::optional<policy::LeasePolicySnapshot> BuildPolicyLeaseSnapshot(std::string const& leaseId) const;

    private:
        bool HasUnreconciledOrActiveLeaseLocked(TaskRecord const& task) const;
        bool ConflictsWithRunningTasksLocked(TaskRecord const& candidate) const;
        void RecomputeProjectReadyStatesLocked(std::string const& projectId);
        void BumpTaskFenceFloorLocked(TaskRecord& task, LeaseRecord& lease);

        std::map<std::string, TaskRecord> tasks_;
        std::map<std::string, LeaseRecord> leases_;
        std::set<std::pair<std::string, policy::CliId>> schedulingHolds_;
        std::uint64_t nextFencingVersion_{ 1 };
        std::uint64_t nextLeaseOrdinal_{ 1 };
    };
}
