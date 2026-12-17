#include "HandoffManager.h"
#include "Sha256Hex.h"

#include <algorithm>
#include <sstream>

namespace mayasaba::handoff
{
    namespace
    {
        HandoffCommandResult Committed(HandoffRecord const& rec, std::string msg)
        {
            HandoffCommandResult r;
            r.resultKind = ResultKind::Committed;
            r.errorCode = policy::ErrorCode::None;
            r.messageEn = std::move(msg);
            r.record = rec;
            return r;
        }

        HandoffCommandResult DuplicateResult(HandoffRecord const& rec)
        {
            HandoffCommandResult r;
            r.resultKind = ResultKind::Duplicate;
            r.errorCode = policy::ErrorCode::None;
            r.messageEn = "Idempotent duplicate BeginSessionHandoff returned existing handoff and hold.";
            r.record = rec;
            return r;
        }

        HandoffCommandResult Refused(policy::ErrorCode code, std::string msg, std::optional<HandoffRecord> rec = std::nullopt)
        {
            HandoffCommandResult r;
            r.resultKind = ResultKind::Refused;
            r.errorCode = code;
            r.messageEn = std::move(msg);
            r.record = std::move(rec);
            return r;
        }

        std::string ComputeRequestDigest(BeginHandoffCommand const& cmd)
        {
            std::vector<std::string> sortedOps = cmd.affectedOperationIds;
            std::sort(sortedOps.begin(), sortedOps.end());
            sortedOps.erase(std::unique(sortedOps.begin(), sortedOps.end()), sortedOps.end());

            std::ostringstream oss;
            oss << cmd.projectId << "|"
                << policy::CliIdName(cmd.cliId) << "|"
                << cmd.sourceSessionId << "|"
                << cmd.approvedEpoch << "|"
                << cmd.graphRevision << "|"
                << cmd.snapshotDigest << "|";
            for (auto const& op : sortedOps)
            {
                oss << op << ",";
            }
            auto hash = mayasaba::Sha256Hex(oss.str());
            return hash.value_or(oss.str());
        }

        bool IsNonterminal(HandoffState state) noexcept
        {
            return state != HandoffState::Absent && state != HandoffState::Completed;
        }
    }

    char const* HandoffStateName(HandoffState state) noexcept
    {
        switch (state)
        {
        case HandoffState::Absent: return "ABSENT";
        case HandoffState::FencingSource: return "FENCING_SOURCE";
        case HandoffState::AwaitingSuccessor: return "AWAITING_SUCCESSOR";
        case HandoffState::Synchronizing: return "SYNCHRONIZING";
        case HandoffState::ReadyToRelease: return "READY_TO_RELEASE";
        case HandoffState::Completed: return "COMPLETED";
        case HandoffState::Blocked: return "BLOCKED";
        }
        return "UNKNOWN";
    }

    HandoffState ParseHandoffState(std::string_view text) noexcept
    {
        if (text == "FENCING_SOURCE") return HandoffState::FencingSource;
        if (text == "AWAITING_SUCCESSOR") return HandoffState::AwaitingSuccessor;
        if (text == "SYNCHRONIZING") return HandoffState::Synchronizing;
        if (text == "READY_TO_RELEASE") return HandoffState::ReadyToRelease;
        if (text == "COMPLETED") return HandoffState::Completed;
        if (text == "BLOCKED") return HandoffState::Blocked;
        return HandoffState::Absent;
    }

    HandoffCommandResult HandoffManager::BlockInternalLocked(
        HandoffRecord& rec,
        policy::ErrorCode code,
        std::string messageEn)
    {
        if (rec.state != HandoffState::Blocked && rec.state != HandoffState::Completed)
        {
            rec.resumeTargetPhase = rec.state;
        }
        rec.state = HandoffState::Blocked;
        rec.holdActive = true; // Never release scheduling hold on block.
        rec.blockedErrorCode = code;
        rec.blockedMessageEn = messageEn;
        rec.recordVersion += 1;
        return Refused(code, std::move(messageEn), rec);
    }

    HandoffCommandResult HandoffManager::BeginSessionHandoff(
        BeginHandoffCommand const& cmd,
        tasks::TaskDagEngine& taskEngine)
    {
        if (cmd.idempotencyKey.empty() || cmd.projectId.empty() ||
            cmd.cliId == policy::CliId::Unknown || cmd.sourceSessionId.empty())
        {
            return Refused(policy::ErrorCode::SchemaInvalid,
                "BeginSessionHandoff requires idempotencyKey, projectId, cliId, and sourceSessionId.");
        }
        if (cmd.approvedEpoch == 0 || cmd.snapshotDigest.empty())
        {
            return Refused(policy::ErrorCode::AuthorityMissing,
                "BeginSessionHandoff requires a non-zero approvedEpoch and snapshotDigest.");
        }
        if (cmd.timeoutMs == 0)
        {
            return Refused(policy::ErrorCode::SchemaInvalid,
                "BeginSessionHandoff requires a positive bounded timeout.");
        }

        std::string const reqDigest = ComputeRequestDigest(cmd);

        // H01 / idempotency check.
        auto idemIt = idempotencyIndex_.find(cmd.idempotencyKey);
        if (idemIt != idempotencyIndex_.end())
        {
            auto existingIt = handoffs_.find(idemIt->second);
            if (existingIt != handoffs_.end())
            {
                if (existingIt->second.requestDigest == reqDigest)
                {
                    return DuplicateResult(existingIt->second);
                }
                return Refused(policy::ErrorCode::InstanceOwnershipConflict,
                    "Idempotency key reused with conflicting BeginSessionHandoff payload.");
            }
        }

        // H13: Closed project cannot open a handoff.
        if (!cmd.projectOpen || cmd.projectClosed)
        {
            return Refused(policy::ErrorCode::IllegalState,
                "Project is closed or not open; explicit Reopen Project is required before handoff.");
        }
        if (!cmd.startPermissionActive || cmd.stopRequested)
        {
            return Refused(policy::ErrorCode::AuthorityRevoked,
                "Start permission is inactive or Stop was requested; cannot start session handoff.");
        }

        // H02: Only one active nonterminal replacement per (projectId, cliId).
        for (auto const& [id, existing] : handoffs_)
        {
            (void)id;
            if (existing.projectId == cmd.projectId &&
                existing.cliId == cmd.cliId &&
                IsNonterminal(existing.state))
            {
                return Refused(policy::ErrorCode::InstanceOwnershipConflict,
                    "Another nonterminal handoff is already active for this project and CLI.");
            }
        }

        // Persist durable hold BEFORE any successor-dependent action, and fence source leases.
        taskEngine.SetSchedulingHold(cmd.projectId, cmd.cliId, true);
        tasks::SessionFenceSummary const fenceSummary = taskEngine.FenceLeasesForSession(
            cmd.projectId,
            cmd.cliId,
            cmd.sourceSessionId,
            "Fenced by Orchestrator Handoff #9 BeginSessionHandoff.");

        std::vector<std::string> uniqueOps = cmd.affectedOperationIds;
        std::sort(uniqueOps.begin(), uniqueOps.end());
        uniqueOps.erase(std::unique(uniqueOps.begin(), uniqueOps.end()), uniqueOps.end());

        HandoffRecord rec;
        rec.handoffId = "handoff-" + std::to_string(nextOrdinal_++);
        rec.idempotencyKey = cmd.idempotencyKey;
        rec.requestDigest = reqDigest;
        rec.projectId = cmd.projectId;
        rec.cliId = cmd.cliId;
        rec.sourceSessionId = cmd.sourceSessionId;
        rec.approvedEpoch = cmd.approvedEpoch;
        rec.graphRevision = cmd.graphRevision;
        rec.snapshotDigest = cmd.snapshotDigest;
        rec.affectedOperationIds = std::move(uniqueOps);
        rec.state = HandoffState::FencingSource;
        rec.resumeTargetPhase = HandoffState::FencingSource;
        rec.holdActive = true;
        rec.recordVersion = 1;
        rec.startedAtActiveMs = cmd.nowActiveMs;
        rec.deadlineActiveMs = cmd.nowActiveMs + cmd.timeoutMs;
        rec.sourceLeasesFenced = true;
        rec.sourceFenceFloor = fenceSummary.newFenceFloor;

        idempotencyIndex_.emplace(rec.idempotencyKey, rec.handoffId);
        handoffs_.emplace(rec.handoffId, rec);
        return Committed(rec, "Handoff started in FENCING_SOURCE with Orchestrator hold and fenced source leases.");
    }

    HandoffCommandResult HandoffManager::ConfirmSourceFenced(
        std::string const& handoffId,
        std::uint64_t expectedRecordVersion,
        SourceFenceProof const& proof,
        tasks::TaskDagEngine const& taskEngine,
        std::uint64_t nowActiveMs)
    {
        auto it = handoffs_.find(handoffId);
        if (it == handoffs_.end())
        {
            return Refused(policy::ErrorCode::AuthorityMissing, "Handoff record not found.");
        }
        HandoffRecord& rec = it->second;
        if (rec.recordVersion != expectedRecordVersion)
        {
            return Refused(policy::ErrorCode::StaleVersion, "Stale expectedRecordVersion on ConfirmSourceFenced.", rec);
        }
        if (rec.state != HandoffState::FencingSource)
        {
            return Refused(policy::ErrorCode::IllegalState, "ConfirmSourceFenced requires FENCING_SOURCE state.", rec);
        }
        if (nowActiveMs > rec.deadlineActiveMs)
        {
            return BlockInternalLocked(rec, policy::ErrorCode::DeadlineExpired,
                "Handoff deadline expired during FENCING_SOURCE; hold retained.");
        }

        // H03 / H04 / H05: All affected leases must be fenced, source retired, effects ceased,
        // and zero unresolved UNKNOWN outcomes may remain.
        if (!proof.allAffectedLeasesFenced || !proof.gatewaySourceRetired ||
            !proof.attributableEffectsCeasedOrRevoked || proof.hasUnresolvedUnknownOutcome)
        {
            return Refused(policy::ErrorCode::PreconditionFailed,
                "Source fence incomplete: leases, Gateway retirement, or physical effect cessation/UNKNOWN check failed.",
                rec);
        }

        // Cross-check TaskDagEngine that scheduling hold is still active for this CLI.
        if (!taskEngine.HasSchedulingHold(rec.projectId, rec.cliId))
        {
            return Refused(policy::ErrorCode::IllegalState,
                "Orchestrator scheduling hold is missing in TaskDagEngine.", rec);
        }

        rec.sourceLeasesFenced = true;
        rec.sourceRetiredByGateway = true;
        rec.sourceEffectsCeased = true;
        rec.state = HandoffState::AwaitingSuccessor;
        rec.resumeTargetPhase = HandoffState::AwaitingSuccessor;
        rec.holdActive = true;
        rec.recordVersion += 1;
        return Committed(rec, "Source session fenced and ceased; transitioned to AWAITING_SUCCESSOR.");
    }

    HandoffCommandResult HandoffManager::AttachSuccessor(
        std::string const& handoffId,
        std::uint64_t expectedRecordVersion,
        SuccessorAttachmentProof const& proof,
        std::uint64_t nowActiveMs)
    {
        auto it = handoffs_.find(handoffId);
        if (it == handoffs_.end())
        {
            return Refused(policy::ErrorCode::AuthorityMissing, "Handoff record not found.");
        }
        HandoffRecord& rec = it->second;
        if (rec.recordVersion != expectedRecordVersion)
        {
            return Refused(policy::ErrorCode::StaleVersion, "Stale expectedRecordVersion on AttachSuccessor.", rec);
        }
        if (rec.state != HandoffState::AwaitingSuccessor)
        {
            return Refused(policy::ErrorCode::IllegalState, "AttachSuccessor requires AWAITING_SUCCESSOR state.", rec);
        }
        if (nowActiveMs > rec.deadlineActiveMs)
        {
            return BlockInternalLocked(rec, policy::ErrorCode::DeadlineExpired,
                "Handoff deadline expired during AWAITING_SUCCESSOR; hold retained.");
        }

        if (!proof.projectOpen || !proof.startPermissionActive || proof.stopRequested)
        {
            return BlockInternalLocked(rec, policy::ErrorCode::AuthorityRevoked,
                "Project closed, Start inactive, or Stop requested while attaching successor.");
        }
        if (proof.projectId != rec.projectId || proof.cliId != rec.cliId)
        {
            return Refused(policy::ErrorCode::ProjectMismatch,
                "Successor session project or CLI identity does not match handoff.", rec);
        }
        if (proof.successorSessionId.empty() || proof.successorSessionId == rec.sourceSessionId)
        {
            return Refused(policy::ErrorCode::IllegalState,
                "Successor session must be distinct from the retired source session.", rec);
        }
        if (std::find(rec.rejectedSuccessorSessionIds.begin(), rec.rejectedSuccessorSessionIds.end(),
                proof.successorSessionId) != rec.rejectedSuccessorSessionIds.end())
        {
            return Refused(policy::ErrorCode::IllegalState,
                "Previously rejected successor session cannot be reattached.", rec);
        }
        if (!proof.nativeProbePassed || !proof.sessionHealthy || !proof.sourceFenceVerified)
        {
            return Refused(policy::ErrorCode::PreconditionFailed,
                "Successor native behavioral probe, health, or source fence verification failed.", rec);
        }

        rec.successorSessionId = proof.successorSessionId;
        rec.successorProbed = true;
        rec.state = HandoffState::Synchronizing;
        rec.resumeTargetPhase = HandoffState::Synchronizing;
        rec.holdActive = true;
        rec.recordVersion += 1;
        return Committed(rec, "Distinct probed successor attached; transitioned to SYNCHRONIZING.");
    }

    HandoffCommandResult HandoffManager::ConfirmSuccessorApplied(
        std::string const& handoffId,
        std::uint64_t expectedRecordVersion,
        SuccessorContextProof const& proof,
        std::uint64_t nowActiveMs)
    {
        auto it = handoffs_.find(handoffId);
        if (it == handoffs_.end())
        {
            return Refused(policy::ErrorCode::AuthorityMissing, "Handoff record not found.");
        }
        HandoffRecord& rec = it->second;
        if (rec.recordVersion != expectedRecordVersion)
        {
            return Refused(policy::ErrorCode::StaleVersion, "Stale expectedRecordVersion on ConfirmSuccessorApplied.", rec);
        }
        if (rec.state != HandoffState::Synchronizing)
        {
            return Refused(policy::ErrorCode::IllegalState, "ConfirmSuccessorApplied requires SYNCHRONIZING state.", rec);
        }
        if (nowActiveMs > rec.deadlineActiveMs)
        {
            return BlockInternalLocked(rec, policy::ErrorCode::DeadlineExpired,
                "Handoff deadline expired during SYNCHRONIZING; hold retained.");
        }

        // H06: Exact epoch, graph, digest, plan application, and affected all-three barrier.
        if (proof.successorSessionId != rec.successorSessionId ||
            proof.appliedEpoch != rec.approvedEpoch ||
            proof.appliedGraphRevision != rec.graphRevision ||
            proof.appliedSnapshotDigest != rec.snapshotDigest ||
            !proof.planApplied ||
            !proof.affectedAllThreeBarrierSatisfied ||
            !proof.evidenceIsApplicationNotAckOnly)
        {
            return Refused(policy::ErrorCode::PreconditionFailed,
                "Successor context/plan application or all-three barrier proof incomplete (transport ACK alone is insufficient).",
                rec);
        }

        rec.contextAndBarrierApplied = true;
        rec.state = HandoffState::ReadyToRelease;
        rec.resumeTargetPhase = HandoffState::ReadyToRelease;
        rec.holdActive = true;
        rec.recordVersion += 1;
        return Committed(rec, "Successor context and barrier application verified; transitioned to READY_TO_RELEASE.");
    }

    HandoffCommandResult HandoffManager::CompleteSessionHandoff(
        std::string const& handoffId,
        std::uint64_t expectedRecordVersion,
        HandoffCompletionRecheck const& recheck,
        tasks::TaskDagEngine& taskEngine,
        std::uint64_t nowActiveMs)
    {
        auto it = handoffs_.find(handoffId);
        if (it == handoffs_.end())
        {
            return Refused(policy::ErrorCode::AuthorityMissing, "Handoff record not found.");
        }
        HandoffRecord& rec = it->second;
        if (rec.recordVersion != expectedRecordVersion)
        {
            return Refused(policy::ErrorCode::StaleVersion, "Stale expectedRecordVersion on CompleteSessionHandoff.", rec);
        }
        if (rec.state != HandoffState::ReadyToRelease)
        {
            return Refused(policy::ErrorCode::IllegalState, "CompleteSessionHandoff requires READY_TO_RELEASE state.", rec);
        }
        if (nowActiveMs > rec.deadlineActiveMs)
        {
            return BlockInternalLocked(rec, policy::ErrorCode::DeadlineExpired,
                "Handoff deadline expired before completion; hold retained.");
        }

        // H07 / H09 / H13 guarded recheck.
        if (!recheck.projectOpen || !recheck.startPermissionActive || recheck.stopRequested)
        {
            return BlockInternalLocked(rec, policy::ErrorCode::AuthorityRevoked,
                "Project closure, inactive Start, or Stop prevents handoff completion; hold retained.");
        }
        if (!recheck.sourceStillFencedAndRetired || recheck.hasUnresolvedUnknownEffects)
        {
            rec.resumeTargetPhase = HandoffState::FencingSource;
            return BlockInternalLocked(rec, policy::ErrorCode::PreconditionFailed,
                "Source fence or physical effect cessation recheck failed; hold retained.");
        }
        if (!recheck.successorStillHealthy)
        {
            rec.rejectedSuccessorSessionIds.push_back(rec.successorSessionId);
            rec.successorSessionId.clear();
            rec.successorProbed = false;
            rec.contextAndBarrierApplied = false;
            rec.resumeTargetPhase = HandoffState::AwaitingSuccessor;
            return BlockInternalLocked(rec, policy::ErrorCode::PreconditionFailed,
                "Successor became unhealthy before completion; handoff blocked pending new successor.");
        }
        if (recheck.currentEpoch != rec.approvedEpoch ||
            recheck.currentGraphRevision != rec.graphRevision ||
            recheck.currentSnapshotDigest != rec.snapshotDigest ||
            !recheck.barrierStillSatisfied)
        {
            rec.contextAndBarrierApplied = false;
            rec.resumeTargetPhase = HandoffState::Synchronizing;
            return BlockInternalLocked(rec, policy::ErrorCode::AuthorityStale,
                "Epoch, graph, snapshot, or barrier became stale before completion; hold retained.");
        }

        // Atomically complete handoff and release ONLY this Orchestrator hold.
        // Handoff never transfers a lease; TaskDagEngine issues new attempts separately.
        rec.state = HandoffState::Completed;
        rec.holdActive = false;
        rec.recordVersion += 1;
        taskEngine.SetSchedulingHold(rec.projectId, rec.cliId, false);
        return Committed(rec, "Handoff COMPLETED and Orchestrator scheduling hold released.");
    }

    HandoffCommandResult HandoffManager::BlockSessionHandoff(
        std::string const& handoffId,
        std::uint64_t expectedRecordVersion,
        policy::ErrorCode reasonCode,
        std::string const& messageEn)
    {
        auto it = handoffs_.find(handoffId);
        if (it == handoffs_.end())
        {
            return Refused(policy::ErrorCode::AuthorityMissing, "Handoff record not found.");
        }
        HandoffRecord& rec = it->second;
        if (rec.recordVersion != expectedRecordVersion)
        {
            return Refused(policy::ErrorCode::StaleVersion, "Stale expectedRecordVersion on BlockSessionHandoff.", rec);
        }
        if (rec.state == HandoffState::Completed || rec.state == HandoffState::Absent)
        {
            return Refused(policy::ErrorCode::IllegalState, "Cannot block a terminal or absent handoff.", rec);
        }

        if (rec.state != HandoffState::Blocked)
        {
            rec.resumeTargetPhase = rec.state;
        }
        rec.state = HandoffState::Blocked;
        rec.holdActive = true;
        rec.blockedErrorCode = reasonCode;
        rec.blockedMessageEn = messageEn;
        rec.recordVersion += 1;
        return Committed(rec, "Handoff transitioned to BLOCKED; scheduling hold retained.");
    }

    HandoffCommandResult HandoffManager::ResumeSessionHandoff(
        std::string const& handoffId,
        std::uint64_t expectedRecordVersion,
        ResumeHandoffCommand const& cmd,
        std::uint64_t nowActiveMs)
    {
        auto it = handoffs_.find(handoffId);
        if (it == handoffs_.end())
        {
            return Refused(policy::ErrorCode::AuthorityMissing, "Handoff record not found.");
        }
        HandoffRecord& rec = it->second;
        if (rec.recordVersion != expectedRecordVersion)
        {
            return Refused(policy::ErrorCode::StaleVersion, "Stale expectedRecordVersion on ResumeSessionHandoff.", rec);
        }
        if (rec.state != HandoffState::Blocked)
        {
            return Refused(policy::ErrorCode::IllegalState, "ResumeSessionHandoff requires BLOCKED state.", rec);
        }
        if (!cmd.projectOpen || !cmd.startPermissionActive || cmd.stopRequested)
        {
            return Refused(policy::ErrorCode::AuthorityRevoked,
                "Current authority (open project, active Start, no Stop) required to resume handoff.", rec);
        }
        if (cmd.newDeadlineActiveMs <= nowActiveMs)
        {
            return Refused(policy::ErrorCode::DeadlineExpired,
                "ResumeSessionHandoff requires a fresh future deadline.", rec);
        }

        if (cmd.priorSuccessorFailed)
        {
            if (!cmd.priorSuccessorRetiredAndFenced)
            {
                return Refused(policy::ErrorCode::PreconditionFailed,
                    "Failed prior successor must be retired and fenced before resuming.", rec);
            }
            if (!rec.successorSessionId.empty())
            {
                rec.rejectedSuccessorSessionIds.push_back(rec.successorSessionId);
                rec.successorSessionId.clear();
            }
            rec.successorProbed = false;
            rec.contextAndBarrierApplied = false;
        }

        // Resume strictly at the earliest phase still needing proof; NEVER directly to COMPLETED.
        HandoffState target = HandoffState::FencingSource;
        if (!cmd.sourceFenceStillValid || !rec.sourceEffectsCeased)
        {
            target = HandoffState::FencingSource;
            rec.sourceEffectsCeased = false;
            rec.sourceRetiredByGateway = false;
        }
        else if (cmd.priorSuccessorFailed || !cmd.successorStillValid || rec.successorSessionId.empty())
        {
            target = HandoffState::AwaitingSuccessor;
            rec.successorProbed = false;
            rec.contextAndBarrierApplied = false;
        }
        else if (!cmd.contextAndBarrierStillApplied || !rec.contextAndBarrierApplied)
        {
            target = HandoffState::Synchronizing;
            rec.contextAndBarrierApplied = false;
        }
        else
        {
            target = (rec.resumeTargetPhase == HandoffState::ReadyToRelease)
                ? HandoffState::ReadyToRelease
                : HandoffState::Synchronizing;
        }

        rec.state = target;
        rec.resumeTargetPhase = target;
        rec.holdActive = true;
        rec.deadlineActiveMs = cmd.newDeadlineActiveMs;
        rec.blockedErrorCode = policy::ErrorCode::None;
        rec.blockedMessageEn.clear();
        rec.recordVersion += 1;
        return Committed(rec, std::string("Handoff resumed at earliest unproved phase: ") + HandoffStateName(target));
    }

    HandoffCommandResult HandoffManager::EnforceDeadline(
        std::string const& handoffId,
        std::uint64_t nowActiveMs)
    {
        auto it = handoffs_.find(handoffId);
        if (it == handoffs_.end())
        {
            return Refused(policy::ErrorCode::AuthorityMissing, "Handoff record not found.");
        }
        HandoffRecord& rec = it->second;
        if (rec.state == HandoffState::Completed || rec.state == HandoffState::Absent)
        {
            return Committed(rec, "Handoff already terminal.");
        }
        if (nowActiveMs > rec.deadlineActiveMs)
        {
            return BlockInternalLocked(rec, policy::ErrorCode::DeadlineExpired,
                "Handoff operational bound expired; transitioned to BLOCKED with hold retained.");
        }
        return Committed(rec, "Handoff within active bound.");
    }

    void HandoffManager::RecordStopRequested(std::string const& projectId)
    {
        for (auto& [id, rec] : handoffs_)
        {
            (void)id;
            if (rec.projectId == projectId && IsNonterminal(rec.state))
            {
                if (rec.state != HandoffState::Blocked)
                {
                    rec.resumeTargetPhase = rec.state;
                }
                rec.state = HandoffState::Blocked;
                rec.holdActive = true;
                rec.blockedErrorCode = policy::ErrorCode::AuthorityRevoked;
                rec.blockedMessageEn = "Explicit Stop issued during handoff; hold retained until fresh Start and reconciliation.";
                rec.recordVersion += 1;
            }
        }
    }

    void HandoffManager::RestoreHandoff(HandoffRecord const& record)
    {
        if (record.handoffId.empty()) return;
        handoffs_[record.handoffId] = record;
        if (!record.idempotencyKey.empty())
        {
            idempotencyIndex_[record.idempotencyKey] = record.handoffId;
        }
        ++nextOrdinal_;
    }

    std::optional<HandoffRecord> HandoffManager::GetHandoff(std::string const& handoffId) const
    {
        auto it = handoffs_.find(handoffId);
        if (it == handoffs_.end()) return std::nullopt;
        return it->second;
    }

    std::optional<HandoffRecord> HandoffManager::FindByIdempotencyKey(std::string const& idempotencyKey) const
    {
        auto idx = idempotencyIndex_.find(idempotencyKey);
        if (idx == idempotencyIndex_.end()) return std::nullopt;
        return GetHandoff(idx->second);
    }

    bool HandoffManager::HasActiveHold(std::string const& projectId, policy::CliId cliId) const
    {
        for (auto const& [id, rec] : handoffs_)
        {
            (void)id;
            if (rec.projectId == projectId && rec.cliId == cliId && rec.holdActive)
            {
                return true;
            }
        }
        return false;
    }
}
