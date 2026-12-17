#include "TaskDagEngine.h"

#include <algorithm>
#include <cwctype>
#include <queue>
#include <set>
#include <sstream>
#include <unordered_map>

namespace mayasaba::tasks
{
    namespace
    {
        constexpr std::uint64_t kMaxTaskActiveMs = 28800000ULL; // C06 D9: 8 active hours

        CommandOutcome Ok(std::string msg, std::optional<LeaseRecord> lease = std::nullopt)
        {
            CommandOutcome o;
            o.ok = true;
            o.errorCode = policy::ErrorCode::None;
            o.messageEn = std::move(msg);
            o.lease = std::move(lease);
            return o;
        }

        CommandOutcome Fail(policy::ErrorCode code, std::string msg)
        {
            CommandOutcome o;
            o.ok = false;
            o.errorCode = code;
            o.messageEn = std::move(msg);
            return o;
        }

        std::wstring NormalizeScopeToken(std::wstring scope)
        {
            std::replace(scope.begin(), scope.end(), L'/', L'\\');
            while (!scope.empty() && scope.front() == L'\\') scope.erase(scope.begin());
            while (!scope.empty() && scope.back() == L'\\') scope.pop_back();
            for (wchar_t& ch : scope) ch = static_cast<wchar_t>(std::towlower(ch));
            return scope;
        }

        bool IsBroadOrUnknownScope(std::wstring const& normalized)
        {
            return normalized.empty() || normalized == L"." || normalized == L"*" ||
                normalized.find(L'*') != std::wstring::npos ||
                normalized.find(L'?') != std::wstring::npos;
        }

        bool ScopesOverlap(std::wstring const& a, std::wstring const& b)
        {
            if (IsBroadOrUnknownScope(a) || IsBroadOrUnknownScope(b)) return true;
            if (a == b) return true;
            if (b.size() > a.size() && b.rfind(a, 0) == 0 && b[a.size()] == L'\\') return true;
            if (a.size() > b.size() && a.rfind(b, 0) == 0 && a[b.size()] == L'\\') return true;
            return false;
        }

        policy::LeasePolicyStatus ToPolicyLeaseStatus(LeaseState state) noexcept
        {
            switch (state)
            {
            case LeaseState::Requested: return policy::LeasePolicyStatus::Requested;
            case LeaseState::Active: return policy::LeasePolicyStatus::Active;
            case LeaseState::Expiring: return policy::LeasePolicyStatus::Expiring;
            case LeaseState::Expired: return policy::LeasePolicyStatus::Expired;
            case LeaseState::Revoking: return policy::LeasePolicyStatus::Revoking;
            case LeaseState::Revoked: return policy::LeasePolicyStatus::Revoked;
            case LeaseState::Released: return policy::LeasePolicyStatus::Released;
            case LeaseState::Blocked: return policy::LeasePolicyStatus::Blocked;
            case LeaseState::Unissued:
            case LeaseState::Unknown:
                return policy::LeasePolicyStatus::Unknown;
            }
            return policy::LeasePolicyStatus::Unknown;
        }

        bool IsLeaseHoldingExecutionSlot(LeaseState state) noexcept
        {
            return state == LeaseState::Requested ||
                state == LeaseState::Active ||
                state == LeaseState::Expiring ||
                state == LeaseState::Revoking ||
                state == LeaseState::Unknown;
        }
    }

    char const* TaskStateName(TaskState state) noexcept
    {
        switch (state)
        {
        case TaskState::Proposed: return "PROPOSED";
        case TaskState::Authorized: return "AUTHORIZED";
        case TaskState::WaitingDependency: return "WAITING_DEPENDENCY";
        case TaskState::Ready: return "READY";
        case TaskState::Running: return "RUNNING";
        case TaskState::Verifying: return "VERIFYING";
        case TaskState::Completed: return "COMPLETED";
        case TaskState::Failed: return "FAILED";
        case TaskState::Blocked: return "BLOCKED";
        case TaskState::Cancelled: return "CANCELLED";
        case TaskState::Invalidated: return "INVALIDATED";
        }
        return "UNKNOWN";
    }

    char const* LeaseStateName(LeaseState state) noexcept
    {
        switch (state)
        {
        case LeaseState::Unissued: return "UNISSUED";
        case LeaseState::Requested: return "REQUESTED";
        case LeaseState::Active: return "ACTIVE";
        case LeaseState::Expiring: return "EXPIRING";
        case LeaseState::Expired: return "EXPIRED";
        case LeaseState::Revoking: return "REVOKING";
        case LeaseState::Revoked: return "REVOKED";
        case LeaseState::Released: return "RELEASED";
        case LeaseState::Unknown: return "UNKNOWN";
        case LeaseState::Blocked: return "BLOCKED";
        }
        return "UNKNOWN";
    }

    bool TaskDagEngine::WriteScopesConflict(TaskContract const& lhs, TaskContract const& rhs)
    {
        if (!lhs.writeCapable && !rhs.writeCapable)
        {
            return false;
        }
        // A write-capable task with an empty writeScope is conservatively treated as conflicting
        // until an explicit disjoint writeScope is declared.
        if ((lhs.writeCapable && lhs.writeScope.empty()) ||
            (rhs.writeCapable && rhs.writeScope.empty()))
        {
            return true;
        }
        if (!lhs.writeCapable || !rhs.writeCapable)
        {
            return false;
        }

        for (auto const& rawA : lhs.writeScope)
        {
            std::wstring const a = NormalizeScopeToken(rawA);
            for (auto const& rawB : rhs.writeScope)
            {
                std::wstring const b = NormalizeScopeToken(rawB);
                if (ScopesOverlap(a, b))
                {
                    return true;
                }
            }
        }
        return false;
    }

    CommandOutcome TaskDagEngine::CreateTask(TaskContract contract)
    {
        if (contract.taskId.empty() || contract.projectId.empty())
        {
            return Fail(policy::ErrorCode::SchemaInvalid, "TaskContract requires non-empty taskId and projectId.");
        }
        if (contract.assignedCli == policy::CliId::Unknown)
        {
            return Fail(policy::ErrorCode::SchemaInvalid, "TaskContract requires a valid assigned CLI.");
        }
        if (contract.approvedEpoch == 0)
        {
            return Fail(policy::ErrorCode::AuthorityMissing, "TaskContract requires a non-zero approvedEpoch.");
        }
        if (tasks_.find(contract.taskId) != tasks_.end())
        {
            return Fail(policy::ErrorCode::IllegalState, "Duplicate taskId already exists in TaskDagEngine.");
        }
        for (auto const& dep : contract.dependencies)
        {
            if (dep == contract.taskId)
            {
                return Fail(policy::ErrorCode::SchemaInvalid, "Task cannot depend on itself.");
            }
        }
        if (contract.maxActiveDurationMs == 0 || contract.maxActiveDurationMs > kMaxTaskActiveMs)
        {
            contract.maxActiveDurationMs = std::min<std::uint64_t>(
                contract.maxActiveDurationMs == 0 ? 3600000ULL : contract.maxActiveDurationMs,
                kMaxTaskActiveMs);
        }

        TaskRecord rec;
        rec.contract = std::move(contract);
        rec.state = TaskState::Proposed;
        rec.recordVersion = 1;
        tasks_.emplace(rec.contract.taskId, std::move(rec));
        return Ok("Task created in PROPOSED state.");
    }

    CommandOutcome TaskDagEngine::AuthorizeTask(
        std::string const& taskId,
        std::uint64_t expectedRecordVersion,
        std::uint64_t currentEpoch)
    {
        auto it = tasks_.find(taskId);
        if (it == tasks_.end())
        {
            return Fail(policy::ErrorCode::AuthorityMissing, "Task not found.");
        }
        TaskRecord& task = it->second;
        if (task.recordVersion != expectedRecordVersion)
        {
            return Fail(policy::ErrorCode::StaleVersion, "Stale expectedRecordVersion on AuthorizeTask.");
        }
        if (task.state != TaskState::Proposed)
        {
            return Fail(policy::ErrorCode::IllegalState, "Task must be in PROPOSED state to authorize.");
        }
        if (task.contract.approvedEpoch != currentEpoch)
        {
            return Fail(policy::ErrorCode::EpochMismatch, "Task contract epoch does not match current approvedEpoch.");
        }
        if (task.contract.blockingCriteriaIds.empty())
        {
            return Fail(policy::ErrorCode::PreconditionFailed, "Task authorization requires at least one acceptance criterion.");
        }

        // Reject authorization if DAG has missing deps or cycles.
        DagValidationResult dag = ValidateDag(task.contract.projectId);
        if (!dag.valid)
        {
            return Fail(dag.errorCode, "Cannot authorize task in invalid DAG: " + dag.messageEn);
        }

        task.state = TaskState::Authorized;
        ++task.recordVersion;
        return Ok("Task authorized.");
    }

    CommandOutcome TaskDagEngine::EvaluateTaskDependencies(std::string const& taskId)
    {
        auto it = tasks_.find(taskId);
        if (it == tasks_.end())
        {
            return Fail(policy::ErrorCode::AuthorityMissing, "Task not found.");
        }
        TaskRecord& task = it->second;
        if (task.state != TaskState::Authorized && task.state != TaskState::WaitingDependency && task.state != TaskState::Ready)
        {
            return Fail(policy::ErrorCode::IllegalState, "Task is not in an evaluable pre-execution state.");
        }

        bool allDepsCompleted = true;
        for (auto const& depId : task.contract.dependencies)
        {
            auto depIt = tasks_.find(depId);
            if (depIt == tasks_.end() || depIt->second.contract.projectId != task.contract.projectId)
            {
                task.state = TaskState::Blocked;
                task.lastErrorMessageEn = "Missing or cross-project dependency: " + depId;
                ++task.recordVersion;
                return Fail(policy::ErrorCode::PreconditionFailed, task.lastErrorMessageEn);
            }
            if (depIt->second.state == TaskState::Failed ||
                depIt->second.state == TaskState::Blocked ||
                depIt->second.state == TaskState::Cancelled ||
                depIt->second.state == TaskState::Invalidated)
            {
                allDepsCompleted = false;
            }
            else if (depIt->second.state != TaskState::Completed)
            {
                allDepsCompleted = false;
            }
        }

        task.state = allDepsCompleted ? TaskState::Ready : TaskState::WaitingDependency;
        ++task.recordVersion;
        return Ok(allDepsCompleted ? "Task dependencies satisfied; READY." : "Task waiting on dependencies.");
    }

    DagValidationResult TaskDagEngine::ValidateDag(std::string const& projectId) const
    {
        DagValidationResult res;
        std::map<std::string, TaskRecord const*> projectTasks;
        for (auto const& [id, rec] : tasks_)
        {
            if (rec.contract.projectId == projectId)
            {
                projectTasks.emplace(id, &rec);
            }
        }

        std::unordered_map<std::string, std::size_t> indegree;
        std::unordered_map<std::string, std::vector<std::string>> dependents;

        for (auto const& [id, rec] : projectTasks)
        {
            indegree.emplace(id, 0);
            for (auto const& depId : rec->contract.dependencies)
            {
                if (depId == id)
                {
                    res.valid = false;
                    res.errorCode = policy::ErrorCode::SchemaInvalid;
                    res.messageEn = "Cycle detected: self-dependency on task " + id;
                    return res;
                }
                if (projectTasks.find(depId) == projectTasks.end())
                {
                    res.valid = false;
                    res.errorCode = policy::ErrorCode::PreconditionFailed;
                    res.messageEn = "Task " + id + " references missing or cross-project dependency " + depId;
                    return res;
                }
                dependents[depId].push_back(id);
                indegree[id] += 1;
            }
        }

        // Kahn's algorithm with deterministic lexicographical ordering.
        std::priority_queue<std::string, std::vector<std::string>, std::greater<std::string>> readyQueue;
        for (auto const& [id, deg] : indegree)
        {
            if (deg == 0) readyQueue.push(id);
        }

        while (!readyQueue.empty())
        {
            std::string cur = readyQueue.top();
            readyQueue.pop();
            res.topologicalOrder.push_back(cur);

            auto depIt = dependents.find(cur);
            if (depIt != dependents.end())
            {
                for (auto const& nextId : depIt->second)
                {
                    std::size_t& deg = indegree[nextId];
                    --deg;
                    if (deg == 0)
                    {
                        readyQueue.push(nextId);
                    }
                }
            }
        }

        if (res.topologicalOrder.size() != projectTasks.size())
        {
            res.valid = false;
            res.errorCode = policy::ErrorCode::IllegalState;
            res.messageEn = "Cycle detected in project task dependency graph.";
            res.topologicalOrder.clear();
            return res;
        }

        res.valid = true;
        res.errorCode = policy::ErrorCode::None;
        res.messageEn = "DAG validated as acyclic.";
        return res;
    }

    void TaskDagEngine::SetSchedulingHold(std::string const& projectId, policy::CliId cliId, bool active)
    {
        auto key = std::make_pair(projectId, cliId);
        if (active)
        {
            schedulingHolds_.insert(std::move(key));
        }
        else
        {
            schedulingHolds_.erase(key);
        }
    }

    bool TaskDagEngine::HasSchedulingHold(std::string const& projectId, policy::CliId cliId) const
    {
        return schedulingHolds_.find(std::make_pair(projectId, cliId)) != schedulingHolds_.end();
    }

    void TaskDagEngine::SyncAdmittedLease(LeaseRecord const& lease)
    {
        if (lease.leaseId.empty() || lease.taskId.empty()) return;
        leases_[lease.leaseId] = lease;
        if (lease.fencingVersion >= nextFencingVersion_)
        {
            nextFencingVersion_ = lease.fencingVersion + 1;
        }
        auto it = tasks_.find(lease.taskId);
        if (it != tasks_.end())
        {
            auto& task = it->second;
            if (lease.fencingVersion > task.minimumValidFencingVersion)
            {
                task.minimumValidFencingVersion = lease.fencingVersion;
            }
            if (lease.state == LeaseState::Active || lease.state == LeaseState::Requested ||
                lease.state == LeaseState::Expiring)
            {
                task.activeLeaseId = lease.leaseId;
                task.activeAttemptId = lease.attemptId;
                task.state = TaskState::Running;
            }
            else if (task.activeLeaseId == lease.leaseId)
            {
                task.activeLeaseId.clear();
            }
        }
    }

    bool TaskDagEngine::HasUnreconciledOrActiveLeaseLocked(TaskRecord const& task) const
    {
        if (task.activeLeaseId.empty()) return false;
        auto it = leases_.find(task.activeLeaseId);
        if (it == leases_.end()) return false;
        return IsLeaseHoldingExecutionSlot(it->second.state);
    }

    bool TaskDagEngine::ConflictsWithRunningTasksLocked(TaskRecord const& candidate) const
    {
        for (auto const& [otherId, otherTask] : tasks_)
        {
            if (otherId == candidate.contract.taskId) continue;
            if (otherTask.contract.projectId != candidate.contract.projectId) continue;

            bool const otherHoldingSlot =
                otherTask.state == TaskState::Running ||
                otherTask.state == TaskState::Verifying ||
                HasUnreconciledOrActiveLeaseLocked(otherTask);
            if (!otherHoldingSlot) continue;

            if (WriteScopesConflict(candidate.contract, otherTask.contract))
            {
                return true;
            }
        }
        return false;
    }

    CommandOutcome TaskDagEngine::RequestAndGrantLease(
        std::string const& taskId,
        LeaseAdmissionContext const& context)
    {
        auto it = tasks_.find(taskId);
        if (it == tasks_.end())
        {
            return Fail(policy::ErrorCode::AuthorityMissing, "Task not found.");
        }
        TaskRecord& task = it->second;

        if (task.contract.projectId != context.projectId)
        {
            return Fail(policy::ErrorCode::ProjectMismatch, "Lease admission projectId mismatch.");
        }
        if (!context.projectOpen)
        {
            return Fail(policy::ErrorCode::IllegalState, "Project is not open; lease admission refused.");
        }
        if (context.stopHold)
        {
            return Fail(policy::ErrorCode::AuthorityRevoked, "Stop hold active; lease admission refused.");
        }
        if (context.paused)
        {
            return Fail(policy::ErrorCode::IllegalState, "Project paused; lease admission refused.");
        }
        if (!context.startPermissionActive)
        {
            return Fail(policy::ErrorCode::AuthorityMissing, "Start permission not active; lease admission refused.");
        }
        if (HasSchedulingHold(task.contract.projectId, task.contract.assignedCli))
        {
            return Fail(policy::ErrorCode::IllegalState, "Orchestrator Handoff #9 scheduling hold is active for this CLI.");
        }
        if (task.contract.approvedEpoch != context.currentApprovedEpoch)
        {
            return Fail(policy::ErrorCode::EpochMismatch, "Task contract epoch is stale relative to current approvedEpoch.");
        }
        if (task.contract.graphRevision != context.currentGraphRevision)
        {
            return Fail(policy::ErrorCode::AuthorityStale, "Task contract graphRevision does not match current graph.");
        }
        if (!task.contract.snapshotDigest.empty() &&
            task.contract.snapshotDigest != context.currentSnapshotDigest)
        {
            return Fail(policy::ErrorCode::AuthorityStale, "Task snapshotDigest is stale relative to current context.");
        }
        if (!context.contextApplied || !context.barrierSatisfied)
        {
            return Fail(policy::ErrorCode::PreconditionFailed, "Context application and all-three synchronization barrier must be satisfied before lease grant.");
        }
        if (!context.confinementProven)
        {
            return Fail(policy::ErrorCode::ConfinementUnproven, "Confinement profile is unproven; lease admission refused.");
        }
        if (context.sessionId.empty())
        {
            return Fail(policy::ErrorCode::AuthorityMissing, "Verified CLI sessionId is required to grant lease.");
        }
        if (HasUnreconciledOrActiveLeaseLocked(task))
        {
            return Fail(policy::ErrorCode::InstanceOwnershipConflict, "Task already has an active or unreconciled lease.");
        }
        if (task.state != TaskState::Ready)
        {
            return Fail(policy::ErrorCode::IllegalState, "Task must be in READY state before granting a lease.");
        }
        if (ConflictsWithRunningTasksLocked(task))
        {
            return Fail(policy::ErrorCode::IllegalState, "Task writeScope conflicts with a currently running task; must serialize.");
        }

        // Single-winner lease grant with strictly monotonic fencingVersion.
        std::uint64_t const fence = nextFencingVersion_++;
        if (fence < task.minimumValidFencingVersion)
        {
            nextFencingVersion_ = task.minimumValidFencingVersion + 1;
        }
        std::uint64_t const assignedFence = std::max(fence, task.minimumValidFencingVersion);
        if (nextFencingVersion_ <= assignedFence)
        {
            nextFencingVersion_ = assignedFence + 1;
        }

        task.attemptSequence += 1;
        std::string const attemptId = task.contract.taskId + "#attempt-" + std::to_string(task.attemptSequence);
        std::string const leaseId = "lease-" + std::to_string(nextLeaseOrdinal_++);

        std::uint64_t const duration = context.leaseDurationMs > 0
            ? std::min(context.leaseDurationMs, task.contract.maxActiveDurationMs)
            : task.contract.maxActiveDurationMs;

        LeaseRecord lease;
        lease.leaseId = leaseId;
        lease.taskId = task.contract.taskId;
        lease.attemptId = attemptId;
        lease.projectId = task.contract.projectId;
        lease.approvedEpoch = task.contract.approvedEpoch;
        lease.assignedCli = task.contract.assignedCli;
        lease.sessionId = context.sessionId;
        lease.state = LeaseState::Active;
        lease.fencingVersion = assignedFence;
        lease.recordVersion = 1;
        lease.issuedAtActiveMs = context.nowActiveMs;
        lease.expiresAtActiveMs = context.nowActiveMs + duration;
        lease.maxExpiresAtActiveMs = context.nowActiveMs + task.contract.maxActiveDurationMs;

        task.activeAttemptId = attemptId;
        task.activeLeaseId = leaseId;
        task.minimumValidFencingVersion = assignedFence;
        task.state = TaskState::Running;
        ++task.recordVersion;

        leases_.emplace(leaseId, lease);
        return Ok("Lease granted and task transitioned to RUNNING.", lease);
    }

    std::vector<std::string> TaskDagEngine::SelectParallelEligibleTasks(std::string const& projectId) const
    {
        std::vector<TaskRecord const*> candidates;
        for (auto const& [id, task] : tasks_)
        {
            if (task.contract.projectId != projectId) continue;
            if (task.state != TaskState::Ready) continue;
            if (HasSchedulingHold(projectId, task.contract.assignedCli)) continue;
            if (HasUnreconciledOrActiveLeaseLocked(task)) continue;
            if (ConflictsWithRunningTasksLocked(task)) continue;
            candidates.push_back(&task);
        }

        std::vector<std::string> selected;
        std::vector<TaskContract const*> chosenContracts;
        for (TaskRecord const* cand : candidates)
        {
            bool conflictWithChosen = false;
            for (TaskContract const* prior : chosenContracts)
            {
                if (WriteScopesConflict(cand->contract, *prior))
                {
                    conflictWithChosen = true;
                    break;
                }
            }
            if (!conflictWithChosen)
            {
                chosenContracts.push_back(&cand->contract);
                selected.push_back(cand->contract.taskId);
            }
        }
        return selected;
    }

    CommandOutcome TaskDagEngine::RenewLease(
        std::string const& leaseId,
        std::uint64_t expectedRecordVersion,
        std::uint64_t nowActiveMs,
        std::uint64_t extensionMs)
    {
        auto it = leases_.find(leaseId);
        if (it == leases_.end())
        {
            return Fail(policy::ErrorCode::AuthorityMissing, "Lease not found.");
        }
        LeaseRecord& lease = it->second;
        if (lease.recordVersion != expectedRecordVersion)
        {
            return Fail(policy::ErrorCode::StaleVersion, "Stale expectedRecordVersion on RenewLease.");
        }
        if (lease.fenced || lease.state != LeaseState::Active)
        {
            return Fail(policy::ErrorCode::AuthorityRevoked, "Cannot renew a non-active or fenced lease.");
        }
        if (nowActiveMs >= lease.expiresAtActiveMs)
        {
            return Fail(policy::ErrorCode::DeadlineExpired, "Cannot renew an already expired lease.");
        }
        if (extensionMs == 0 || nowActiveMs + extensionMs > lease.maxExpiresAtActiveMs)
        {
            return Fail(policy::ErrorCode::DeadlineExpired, "Requested renewal exceeds maximum task active duration bound.");
        }

        lease.expiresAtActiveMs = nowActiveMs + extensionMs;
        lease.renewCount += 1;
        lease.recordVersion += 1;
        return Ok("Lease renewed.", lease);
    }

    void TaskDagEngine::BumpTaskFenceFloorLocked(TaskRecord& task, LeaseRecord& lease)
    {
        lease.fenced = true;
        std::uint64_t const nextFence = nextFencingVersion_++;
        if (task.minimumValidFencingVersion <= lease.fencingVersion)
        {
            task.minimumValidFencingVersion = std::max(nextFence, lease.fencingVersion + 1);
        }
        else
        {
            task.minimumValidFencingVersion = std::max(task.minimumValidFencingVersion, nextFence);
        }
        if (nextFencingVersion_ <= task.minimumValidFencingVersion)
        {
            nextFencingVersion_ = task.minimumValidFencingVersion + 1;
        }
    }

    CommandOutcome TaskDagEngine::BeginLeaseExpiry(std::string const& leaseId, std::uint64_t nowActiveMs)
    {
        auto it = leases_.find(leaseId);
        if (it == leases_.end())
        {
            return Fail(policy::ErrorCode::AuthorityMissing, "Lease not found.");
        }
        LeaseRecord& lease = it->second;
        if (lease.state != LeaseState::Active)
        {
            return Fail(policy::ErrorCode::IllegalState, "Only ACTIVE leases can begin expiry.");
        }
        if (nowActiveMs < lease.expiresAtActiveMs)
        {
            return Fail(policy::ErrorCode::PreconditionFailed, "Lease deadline has not elapsed yet.");
        }

        auto taskIt = tasks_.find(lease.taskId);
        if (taskIt != tasks_.end())
        {
            BumpTaskFenceFloorLocked(taskIt->second, lease);
        }
        lease.state = LeaseState::Expiring;
        lease.recordVersion += 1;
        return Ok("Lease expiry started and fencing floor raised.", lease);
    }

    CommandOutcome TaskDagEngine::ConfirmLeaseExpired(std::string const& leaseId, bool effectsCeased)
    {
        auto it = leases_.find(leaseId);
        if (it == leases_.end())
        {
            return Fail(policy::ErrorCode::AuthorityMissing, "Lease not found.");
        }
        LeaseRecord& lease = it->second;
        if (lease.state != LeaseState::Expiring)
        {
            return Fail(policy::ErrorCode::IllegalState, "Lease must be in EXPIRING state to confirm expiry.");
        }

        auto taskIt = tasks_.find(lease.taskId);
        if (taskIt != tasks_.end())
        {
            BumpTaskFenceFloorLocked(taskIt->second, lease);
            if (!effectsCeased)
            {
                lease.state = LeaseState::Unknown;
                lease.recordVersion += 1;
                taskIt->second.state = TaskState::Blocked;
                taskIt->second.lastErrorMessageEn = "Lease expired without verified effect cessation; outcome UNKNOWN.";
                taskIt->second.recordVersion += 1;
                return Fail(policy::ErrorCode::PreconditionFailed, taskIt->second.lastErrorMessageEn);
            }
            if (taskIt->second.state == TaskState::Running)
            {
                taskIt->second.state = TaskState::Ready; // Eligible for a new fenced attempt after reconciliation.
                taskIt->second.activeLeaseId.clear();
                taskIt->second.recordVersion += 1;
            }
        }

        lease.state = LeaseState::Expired;
        lease.recordVersion += 1;
        return Ok("Lease expiry confirmed with verified effect cessation.", lease);
    }

    CommandOutcome TaskDagEngine::RevokeLease(
        std::string const& leaseId,
        std::string const& reasonEn,
        bool effectsCeasedImmediately)
    {
        auto it = leases_.find(leaseId);
        if (it == leases_.end())
        {
            return Fail(policy::ErrorCode::AuthorityMissing, "Lease not found.");
        }
        LeaseRecord& lease = it->second;
        if (lease.state != LeaseState::Active && lease.state != LeaseState::Expiring && lease.state != LeaseState::Requested)
        {
            return Fail(policy::ErrorCode::IllegalState, "Lease cannot be revoked from current state.");
        }

        auto taskIt = tasks_.find(lease.taskId);
        if (taskIt != tasks_.end())
        {
            BumpTaskFenceFloorLocked(taskIt->second, lease);
            taskIt->second.lastErrorMessageEn = reasonEn;
            if (effectsCeasedImmediately)
            {
                if (taskIt->second.state == TaskState::Running || taskIt->second.state == TaskState::Verifying)
                {
                    taskIt->second.state = TaskState::Ready;
                    taskIt->second.activeLeaseId.clear();
                    taskIt->second.recordVersion += 1;
                }
            }
        }

        lease.state = effectsCeasedImmediately ? LeaseState::Revoked : LeaseState::Revoking;
        lease.recordVersion += 1;
        return Ok(effectsCeasedImmediately ? "Lease fenced and revoked." : "Lease fenced and revoking pending cessation proof.", lease);
    }

    CommandOutcome TaskDagEngine::ConfirmLeaseRevoked(std::string const& leaseId, bool effectsCeased)
    {
        auto it = leases_.find(leaseId);
        if (it == leases_.end())
        {
            return Fail(policy::ErrorCode::AuthorityMissing, "Lease not found.");
        }
        LeaseRecord& lease = it->second;
        if (lease.state != LeaseState::Revoking)
        {
            return Fail(policy::ErrorCode::IllegalState, "Lease must be in REVOKING state.");
        }
        if (!effectsCeased)
        {
            lease.state = LeaseState::Unknown;
            lease.recordVersion += 1;
            auto taskIt = tasks_.find(lease.taskId);
            if (taskIt != tasks_.end())
            {
                taskIt->second.state = TaskState::Blocked;
                taskIt->second.lastErrorMessageEn = "Lease revocation cessation unverified; physical outcome UNKNOWN.";
                taskIt->second.recordVersion += 1;
            }
            return Fail(policy::ErrorCode::PreconditionFailed, "Cannot confirm revocation without verified effect cessation.");
        }

        lease.state = LeaseState::Revoked;
        lease.recordVersion += 1;
        auto taskIt = tasks_.find(lease.taskId);
        if (taskIt != tasks_.end())
        {
            if (taskIt->second.state == TaskState::Running || taskIt->second.state == TaskState::Verifying)
            {
                taskIt->second.state = TaskState::Ready;
                taskIt->second.activeLeaseId.clear();
                taskIt->second.recordVersion += 1;
            }
        }
        return Ok("Lease revocation confirmed.", lease);
    }

    SessionFenceSummary TaskDagEngine::FenceLeasesForSession(
        std::string const& projectId,
        policy::CliId cliId,
        std::string const& sessionId,
        std::string const& reasonEn)
    {
        SessionFenceSummary summary;
        for (auto& [leaseId, lease] : leases_)
        {
            if (lease.projectId != projectId || lease.assignedCli != cliId || lease.sessionId != sessionId)
            {
                continue;
            }
            if (lease.state == LeaseState::Active ||
                lease.state == LeaseState::Expiring ||
                lease.state == LeaseState::Requested)
            {
                auto taskIt = tasks_.find(lease.taskId);
                if (taskIt != tasks_.end())
                {
                    BumpTaskFenceFloorLocked(taskIt->second, lease);
                    taskIt->second.lastErrorMessageEn = reasonEn;
                    summary.affectedTaskIds.push_back(lease.taskId);
                    summary.newFenceFloor = std::max(summary.newFenceFloor, taskIt->second.minimumValidFencingVersion);
                }
                else
                {
                    lease.fenced = true;
                }
                lease.state = LeaseState::Revoking;
                lease.recordVersion += 1;
                summary.fencedLeaseIds.push_back(leaseId);
                summary.fencedLeaseCount += 1;
            }
        }
        if (summary.newFenceFloor == 0)
        {
            summary.newFenceFloor = nextFencingVersion_++;
        }
        return summary;
    }

    void TaskDagEngine::RecomputeProjectReadyStatesLocked(std::string const& projectId)
    {
        for (auto& [id, task] : tasks_)
        {
            if (task.contract.projectId != projectId) continue;
            if (task.state != TaskState::WaitingDependency && task.state != TaskState::Authorized) continue;

            bool allCompleted = true;
            for (auto const& depId : task.contract.dependencies)
            {
                auto depIt = tasks_.find(depId);
                if (depIt == tasks_.end() || depIt->second.state != TaskState::Completed)
                {
                    allCompleted = false;
                    break;
                }
            }
            if (allCompleted)
            {
                task.state = TaskState::Ready;
                ++task.recordVersion;
            }
        }
    }

    CommandOutcome TaskDagEngine::SubmitAttemptResult(
        std::string const& taskId,
        std::string const& attemptId,
        std::string const& leaseId,
        std::uint64_t fencingVersion,
        std::uint64_t expectedEpoch,
        std::uint64_t nowActiveMs,
        bool attemptSucceeded,
        bool blockingCriteriaPassed,
        std::string const& diagnosticEn)
    {
        auto taskIt = tasks_.find(taskId);
        if (taskIt == tasks_.end())
        {
            return Fail(policy::ErrorCode::AuthorityMissing, "Task not found.");
        }
        TaskRecord& task = taskIt->second;

        auto leaseIt = leases_.find(leaseId);
        if (leaseIt == leases_.end())
        {
            return Fail(policy::ErrorCode::AuthorityMissing, "Lease not found; result rejected.");
        }
        LeaseRecord& lease = leaseIt->second;

        if (lease.taskId != taskId || lease.attemptId != attemptId || task.activeLeaseId != leaseId)
        {
            return Fail(policy::ErrorCode::AuthorityStale, "Attempt or lease identity does not match active task attempt.");
        }
        if (expectedEpoch != task.contract.approvedEpoch)
        {
            return Fail(policy::ErrorCode::EpochMismatch, "Result epoch mismatches task approvedEpoch.");
        }
        if (lease.fenced || lease.state == LeaseState::Revoking || lease.state == LeaseState::Revoked)
        {
            return Fail(policy::ErrorCode::AuthorityRevoked, "Result rejected: lease was fenced or revoked.");
        }
        if (lease.state == LeaseState::Expiring || lease.state == LeaseState::Expired || nowActiveMs >= lease.expiresAtActiveMs)
        {
            return Fail(policy::ErrorCode::DeadlineExpired, "Result rejected: lease has expired.");
        }
        if (lease.state != LeaseState::Active)
        {
            return Fail(policy::ErrorCode::IllegalState, "Result rejected: lease is not ACTIVE.");
        }
        if (fencingVersion == 0 ||
            fencingVersion != lease.fencingVersion ||
            fencingVersion < task.minimumValidFencingVersion)
        {
            return Fail(policy::ErrorCode::StaleVersion, "Result rejected: stale fencingVersion.");
        }
        if (task.state != TaskState::Running && task.state != TaskState::Verifying)
        {
            return Fail(policy::ErrorCode::IllegalState, "Task is not in RUNNING/VERIFYING state.");
        }

        // Advance through VERIFYING before terminal transition.
        task.state = TaskState::Verifying;
        task.lastErrorMessageEn = diagnosticEn;

        if (attemptSucceeded && blockingCriteriaPassed)
        {
            task.state = TaskState::Completed;
            lease.state = LeaseState::Released;
            lease.recordVersion += 1;
            task.activeLeaseId.clear();
            ++task.recordVersion;
            RecomputeProjectReadyStatesLocked(task.contract.projectId);
            return Ok("Attempt result verified and task COMPLETED; lease RELEASED.", lease);
        }

        task.state = TaskState::Failed;
        lease.state = LeaseState::Released;
        lease.recordVersion += 1;
        task.activeLeaseId.clear();
        ++task.recordVersion;
        return Fail(policy::ErrorCode::PreconditionFailed,
            attemptSucceeded ? "Blocking acceptance criteria did not pass; task marked FAILED." : "Task attempt failed: " + diagnosticEn);
    }

    CommandOutcome TaskDagEngine::CancelTask(
        std::string const& taskId,
        std::uint64_t expectedRecordVersion,
        bool effectsCeased)
    {
        auto it = tasks_.find(taskId);
        if (it == tasks_.end())
        {
            return Fail(policy::ErrorCode::AuthorityMissing, "Task not found.");
        }
        TaskRecord& task = it->second;
        if (task.recordVersion != expectedRecordVersion)
        {
            return Fail(policy::ErrorCode::StaleVersion, "Stale expectedRecordVersion on CancelTask.");
        }
        if (task.state == TaskState::Completed || task.state == TaskState::Cancelled)
        {
            return Fail(policy::ErrorCode::IllegalState, "Terminal task cannot be cancelled.");
        }
        if (!task.activeLeaseId.empty())
        {
            auto leaseIt = leases_.find(task.activeLeaseId);
            if (leaseIt != leases_.end() && IsLeaseHoldingExecutionSlot(leaseIt->second.state))
            {
                BumpTaskFenceFloorLocked(task, leaseIt->second);
                leaseIt->second.state = effectsCeased ? LeaseState::Revoked : LeaseState::Unknown;
                leaseIt->second.recordVersion += 1;
            }
        }
        if (!effectsCeased)
        {
            task.state = TaskState::Blocked;
            task.lastErrorMessageEn = "Task cancellation requested but physical effects remain UNKNOWN.";
            ++task.recordVersion;
            return Fail(policy::ErrorCode::PreconditionFailed, task.lastErrorMessageEn);
        }
        task.state = TaskState::Cancelled;
        task.activeLeaseId.clear();
        ++task.recordVersion;
        return Ok("Task cancelled and affected lease revoked.");
    }

    CommandOutcome TaskDagEngine::BlockTask(
        std::string const& taskId,
        std::uint64_t expectedRecordVersion,
        std::string const& reasonEn)
    {
        auto it = tasks_.find(taskId);
        if (it == tasks_.end())
        {
            return Fail(policy::ErrorCode::AuthorityMissing, "Task not found.");
        }
        TaskRecord& task = it->second;
        if (task.recordVersion != expectedRecordVersion)
        {
            return Fail(policy::ErrorCode::StaleVersion, "Stale expectedRecordVersion on BlockTask.");
        }
        if (task.state == TaskState::Completed || task.state == TaskState::Cancelled || task.state == TaskState::Invalidated)
        {
            return Fail(policy::ErrorCode::IllegalState, "Terminal task cannot transition to BLOCKED.");
        }
        task.state = TaskState::Blocked;
        task.lastErrorMessageEn = reasonEn;
        ++task.recordVersion;
        return Ok("Task marked BLOCKED.");
    }

    std::optional<TaskRecord> TaskDagEngine::GetTask(std::string const& taskId) const
    {
        auto it = tasks_.find(taskId);
        if (it == tasks_.end()) return std::nullopt;
        return it->second;
    }

    std::optional<LeaseRecord> TaskDagEngine::GetLease(std::string const& leaseId) const
    {
        auto it = leases_.find(leaseId);
        if (it == leases_.end()) return std::nullopt;
        return it->second;
    }

    std::optional<policy::LeasePolicySnapshot> TaskDagEngine::BuildPolicyLeaseSnapshot(std::string const& leaseId) const
    {
        auto leaseIt = leases_.find(leaseId);
        if (leaseIt == leases_.end()) return std::nullopt;
        LeaseRecord const& lease = leaseIt->second;

        std::uint64_t minFence = 1;
        auto taskIt = tasks_.find(lease.taskId);
        if (taskIt != tasks_.end())
        {
            minFence = taskIt->second.minimumValidFencingVersion;
        }

        policy::LeasePolicySnapshot snap;
        snap.leaseId = lease.leaseId;
        snap.taskId = lease.taskId;
        snap.attemptId = lease.attemptId;
        snap.projectId = lease.projectId;
        snap.approvedEpoch = lease.approvedEpoch;
        snap.assignedCli = lease.assignedCli;
        snap.status = ToPolicyLeaseStatus(lease.state);
        snap.fencingVersion = lease.fencingVersion;
        snap.minimumAcceptedFencingVersion = minFence;
        snap.fenced = lease.fenced;
        snap.expiresAtActiveMs = lease.expiresAtActiveMs;
        return snap;
    }
}
