// UXE-10 Recovery Inspector -- projection suite.
//
// Proves:
//   (a) One row group is produced per source class: directory operation,
//       cleanup journal, publication journal, handoff, task/lease and an
//       Action Center item, each carrying operation identity, project identity,
//       durable state, physical state, uncertainty reason and evidence.
//   (b) An UNKNOWN outcome is preserved as an evidence status and is never
//       converted into an automatic retry.
//   (c) No mutating action is offered when the owning record does not
//       demonstrate its preconditions; the refusal states the missing proof.
//   (d) An action is offered when the owning record does demonstrate them.
//   (e) BLOCKED (an operational disposition) and UNKNOWN (an evidence status)
//       are independent: a blocked operation can still have an unknown outcome.
//   (f) The view is project-scoped; foreign records are counted and stated,
//       and a directory operation with no project identity is never guessed in.
//   (g) The view is deterministic under input reordering and mutates nothing.
//   (h) The view is bounded and reports its own incompleteness.
//   (i) Empty input states absence, and incomplete owner input is not a clear
//       project.
//
// This is a pure projection suite: it links no product source beyond the
// header-only projection, and it creates no window and no store.

#include "../Mayasaba/RecoveryInspectorProjection.h"

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#define EXPECT(cond) \
    do { \
        if (!(cond)) { \
            throw std::runtime_error(std::string("Assertion failed: ") + #cond + " at " + \
                __FILE__ + ":" + std::to_string(__LINE__)); \
        } \
    } while (0)

namespace
{
    using namespace mayasaba;
    namespace recovery = mayasaba::recovery;

    int gPassed = 0;
    std::vector<std::string> gFailures;

    void RunTest(char const* id, char const* title, void (*fn)())
    {
        std::cout << "  [" << id << "] " << title << " ... " << std::flush;
        try
        {
            fn();
            ++gPassed;
            std::cout << "PASS\n";
        }
        catch (std::exception const& ex)
        {
            gFailures.push_back(std::string(id) + ": " + ex.what());
            std::cout << "FAIL: " << ex.what() << "\n";
        }
    }

    bool Contains(std::string const& text, std::string const& needle)
    {
        return text.find(needle) != std::string::npos;
    }

    bool AnyNoteContains(recovery::RecoveryView const& view, std::string const& needle)
    {
        for (auto const& note : view.notesEn)
            if (Contains(note, needle)) return true;
        return false;
    }

    recovery::RecoveryObligation const* Find(
        recovery::RecoveryView const& view,
        recovery::RecoverySource source,
        std::string const& operationId)
    {
        for (auto const& obligation : view.obligations)
            if (obligation.source == source && obligation.operationId == operationId)
                return &obligation;
        return nullptr;
    }

    // A permitted action must be fully described; a refused one must name why
    // and must not carry a label that could be mistaken for an authorization.
    void CheckActionInvariants(recovery::RecoveryView const& view)
    {
        for (auto const& obligation : view.obligations)
        {
            if (obligation.action.permitted)
            {
                EXPECT(!obligation.action.labelEn.empty());
                EXPECT(!obligation.action.ownerCommand.empty());
                EXPECT(!obligation.action.consequencesEn.empty());
                EXPECT(obligation.action.refusalReasonEn.empty());
            }
            else
            {
                EXPECT(obligation.action.labelEn.empty());
                EXPECT(obligation.action.consequencesEn.empty());
                EXPECT(!obligation.action.refusalReasonEn.empty());
            }
            EXPECT(obligation.action.labelEn != "Retry");
            EXPECT(obligation.action.ownerCommand != "Retry");
        }
    }

    // ---- Record factories --------------------------------------------
    recovery::AttributedDirectoryOperation DirectoryOperation(
        std::string projectId, std::string operationId, std::string state,
        std::string observedIdentity, std::string errorMessage)
    {
        recovery::AttributedDirectoryOperation attributed;
        attributed.projectId = std::move(projectId);
        attributed.record.operationId = std::move(operationId);
        attributed.record.state = std::move(state);
        attributed.record.observedIdentity = std::move(observedIdentity);
        attributed.record.errorMessage = std::move(errorMessage);
        attributed.record.parentPath = "C:\\projects";
        attributed.record.folderName = "example";
        attributed.record.targetPath = "C:\\projects\\example";
        attributed.record.createdAt = "2026-12-10T00:00:00Z";
        attributed.record.updatedAt = "2026-12-10T00:00:01Z";
        return attributed;
    }

    Storage::CleanupJournalEntry CleanupEntry(
        std::string projectId, std::string path, std::string state, std::string reason)
    {
        Storage::CleanupJournalEntry entry;
        entry.projectId = std::move(projectId);
        entry.stagedPath = std::move(path);
        entry.state = std::move(state);
        entry.reasonEn = std::move(reason);
        return entry;
    }

    Storage::CleanupRecoveryOutcome CleanupOutcome(
        std::string projectId, std::string path, std::string state,
        bool bytesPresent, bool resolved, std::string reason)
    {
        Storage::CleanupRecoveryOutcome outcome;
        outcome.projectId = std::move(projectId);
        outcome.stagedPath = std::move(path);
        outcome.state = std::move(state);
        outcome.bytesPresent = bytesPresent;
        outcome.resolved = resolved;
        outcome.reasonEn = std::move(reason);
        return outcome;
    }

    PublicationJournalStorageRecord Publication(
        std::string projectId, std::string publicationId, std::string state)
    {
        PublicationJournalStorageRecord record;
        record.publicationId = std::move(publicationId);
        record.projectId = std::move(projectId);
        record.taskId = "task-1";
        record.attemptId = "attempt-1";
        record.fencingVersion = 7;
        record.state = std::move(state);
        record.journalDirectory = "C:\\evidence\\journal";
        record.payloadJson = "{\"files\":[]}";
        record.createdAtUtc = "2026-12-10T00:00:00Z";
        record.updatedAtUtc = "2026-12-10T00:00:02Z";
        return record;
    }

    HandoffStorageRecord Handoff(std::string projectId, std::string handoffId, std::string state)
    {
        HandoffStorageRecord record;
        record.handoffId = std::move(handoffId);
        record.projectId = std::move(projectId);
        record.cliKey = "claude-code";
        record.sourceSessionId = "session-old";
        record.successorSessionId = "session-new";
        record.state = std::move(state);
        record.resumeTargetPhase = "FENCING_SOURCE";
        record.recordVersion = 3;
        record.updatedAtUtc = "2026-12-10T00:00:00Z";
        return record;
    }

    TaskRecord Task(std::string projectId, std::string taskId, std::string state, std::string error = {})
    {
        TaskRecord record;
        record.taskId = std::move(taskId);
        record.projectId = std::move(projectId);
        record.state = std::move(state);
        record.recordVersion = 2;
        record.lastErrorEn = std::move(error);
        record.updatedAtUtc = "2026-12-10T00:00:00Z";
        return record;
    }

    LeaseRecord Lease(
        std::string projectId, std::string leaseId, std::string taskId,
        std::string state, std::string error = {})
    {
        LeaseRecord record;
        record.leaseId = std::move(leaseId);
        record.projectId = std::move(projectId);
        record.taskId = std::move(taskId);
        record.state = std::move(state);
        record.recordVersion = 4;
        record.fencingVersion = 9;
        record.lastErrorEn = std::move(error);
        record.updatedAtUtc = "2026-12-10T00:00:00Z";
        return record;
    }

    ActionCenterItem ActionItem(
        std::string projectId, std::string itemId, ActionCenterKind kind,
        std::string state, std::string availableAction)
    {
        ActionCenterItem item;
        item.itemId = std::move(itemId);
        item.projectId = std::move(projectId);
        item.sourceOwner = "WORKSPACE_MANAGER";
        item.sourceRecordId = "source-1";
        item.sourceRecordVersion = "11";
        item.kind = kind;
        item.state = std::move(state);
        item.titleEn = "An owner obligation";
        item.explanationEn = "The owning service recorded this obligation.";
        item.sourceReference = "workspace publication pub-1";
        item.availableAction = std::move(availableAction);
        return item;
    }

    // ---- Tests ---------------------------------------------------------
    void TestDirectoryOperationGroup()
    {
        recovery::RecoveryInputs inputs;
        inputs.projectId = "project-a";
        inputs.directoryOperations.push_back(
            DirectoryOperation("project-a", "dir-1", "INTENDED", "", "PHYSICAL_OUTCOME_UNKNOWN"));

        auto view = recovery::BuildRecoveryView(inputs);
        EXPECT(view.obligations.size() == 1);
        auto const& row = view.obligations[0];
        EXPECT(row.source == recovery::RecoverySource::DirectoryOperation);
        EXPECT(row.operationId == "dir-1");
        EXPECT(row.projectId == "project-a");
        EXPECT(row.sourceOwner == "PROJECT_SERVICE");
        EXPECT(Contains(row.durableStateEn, "INTENDED"));
        EXPECT(Contains(row.physicalStateEn, "No observed folder identity"));
        EXPECT(row.outcomeUnknown);
        EXPECT(row.operationBlocked);
        EXPECT(!row.uncertaintyReasonEn.empty());
        EXPECT(!row.action.permitted);
        EXPECT(Contains(row.action.refusalReasonEn, "No retry"));
        EXPECT(!row.evidence.empty());
        CheckActionInvariants(view);

        // A BOUND operation is settled and is stated as omitted, not silently dropped.
        inputs.directoryOperations.push_back(
            DirectoryOperation("project-a", "dir-2", "BOUND", "identity-2", ""));
        view = recovery::BuildRecoveryView(inputs);
        EXPECT(view.obligations.size() == 1);
        EXPECT(AnyNoteContains(view, "settled or non-recovery"));

        // A record with no project identity is never guessed into this project.
        inputs.directoryOperations.push_back(
            DirectoryOperation("", "dir-3", "INTENDED", "", ""));
        view = recovery::BuildRecoveryView(inputs);
        EXPECT(view.obligations.size() == 1);
        EXPECT(AnyNoteContains(view, "carried no project identity"));
    }

    void TestCleanupJournalGroup()
    {
        recovery::RecoveryInputs inputs;
        inputs.projectId = "project-a";
        inputs.cleanupJournal.push_back(
            CleanupEntry("project-a", "C:\\staged\\a.bin", "PENDING", "intent recorded"));
        inputs.cleanupRecoveryOutcomes.push_back(
            CleanupOutcome("project-a", "C:\\staged\\a.bin", "UNCERTAIN", false, false, "could not observe"));

        auto view = recovery::BuildRecoveryView(inputs);
        EXPECT(view.obligations.size() == 1);
        auto const& row = view.obligations[0];
        EXPECT(row.source == recovery::RecoverySource::CleanupJournal);
        EXPECT(row.operationId == "C:\\staged\\a.bin");
        EXPECT(row.sourceOwner == "SQLITE_STORAGE");
        EXPECT(Contains(row.physicalStateEn, "did not establish whether the bytes are present"));
        EXPECT(Contains(row.uncertaintyReasonEn, "neither success nor failure"));
        EXPECT(row.outcomeUnknown);
        EXPECT(row.action.permitted);
        EXPECT(row.action.labelEn == "Recheck outcome");
        EXPECT(row.action.ownerCommand == "RecoverInterruptedCleanups");
        EXPECT(Contains(row.action.consequencesEn, "deletes no bytes"));
        CheckActionInvariants(view);

        // No paired outcome: presence is stated as unrecorded, never as absent.
        inputs.cleanupJournal.push_back(
            CleanupEntry("project-a", "C:\\staged\\b.bin", "FAILED", "removal attempt threw"));
        view = recovery::BuildRecoveryView(inputs);
        EXPECT(view.obligations.size() == 2);
        auto const* failed = Find(view, recovery::RecoverySource::CleanupJournal, "C:\\staged\\b.bin");
        EXPECT(failed != nullptr);
        EXPECT(Contains(failed->physicalStateEn, "No recovery outcome is recorded"));
        EXPECT(failed->action.permitted);

        // A settled intent is omitted and counted.
        inputs.cleanupJournal.push_back(
            CleanupEntry("project-a", "C:\\staged\\c.bin", "DELETED", "removed"));
        view = recovery::BuildRecoveryView(inputs);
        EXPECT(view.obligations.size() == 2);
        EXPECT(AnyNoteContains(view, "cleanup journal record(s)"));
    }

    void TestPublicationJournalGroup()
    {
        recovery::RecoveryInputs inputs;
        inputs.projectId = "project-a";
        inputs.publicationJournals.push_back(Publication("project-a", "pub-1", "COMMITTING"));
        inputs.publicationJournals.push_back(Publication("project-a", "pub-2", "INTERRUPTED_UNKNOWN"));
        inputs.publicationJournals.push_back(Publication("project-a", "pub-3", "PUBLISHED"));
        inputs.publicationJournals.push_back(Publication("project-a", "pub-4", "CONFLICT_DETECTED"));

        auto view = recovery::BuildRecoveryView(inputs);
        EXPECT(view.obligations.size() == 3);

        auto const* committing = Find(view, recovery::RecoverySource::PublicationJournal, "pub-1");
        EXPECT(committing != nullptr);
        EXPECT(committing->outcomeUnknown);
        EXPECT(committing->operationBlocked);
        EXPECT(committing->action.permitted);
        EXPECT(committing->action.ownerCommand == "RecoverInterruptedPublication");
        EXPECT(Contains(committing->physicalStateEn, "not interpreted by this projection"));

        auto const* unknown = Find(view, recovery::RecoverySource::PublicationJournal, "pub-2");
        EXPECT(unknown != nullptr);
        EXPECT(Contains(unknown->uncertaintyReasonEn, "neither published nor rolled back"));

        auto const* conflict = Find(view, recovery::RecoverySource::PublicationJournal, "pub-4");
        EXPECT(conflict != nullptr);
        EXPECT(!conflict->action.permitted);
        EXPECT(Contains(conflict->action.refusalReasonEn, "resolved by the user"));

        EXPECT(Find(view, recovery::RecoverySource::PublicationJournal, "pub-3") == nullptr);
        EXPECT(AnyNoteContains(view, "publication journal record(s)"));
        CheckActionInvariants(view);
    }

    void TestHandoffGroup()
    {
        recovery::RecoveryInputs inputs;
        inputs.projectId = "project-a";

        auto ready = Handoff("project-a", "handoff-1", "BLOCKED");
        ready.sourceLeasesFenced = true;
        ready.sourceRetiredByGateway = true;
        ready.sourceEffectsCeased = true;
        ready.blockedMessageEn = "Waiting for a successor.";
        inputs.handoffs.push_back(ready);

        auto missingEffects = Handoff("project-a", "handoff-2", "BLOCKED");
        missingEffects.sourceLeasesFenced = true;
        missingEffects.sourceRetiredByGateway = true;
        missingEffects.sourceEffectsCeased = false;
        inputs.handoffs.push_back(missingEffects);

        inputs.handoffs.push_back(Handoff("project-a", "handoff-3", "COMPLETED"));

        auto view = recovery::BuildRecoveryView(inputs);
        EXPECT(view.obligations.size() == 2);

        auto const* permitted = Find(view, recovery::RecoverySource::Handoff, "handoff-1");
        EXPECT(permitted != nullptr);
        EXPECT(permitted->action.permitted);
        EXPECT(permitted->action.labelEn == "Resume handoff");
        EXPECT(permitted->action.ownerCommand == "ResumeSessionHandoff");
        EXPECT(Contains(permitted->action.consequencesEn, "may refuse"));

        auto const* refused = Find(view, recovery::RecoverySource::Handoff, "handoff-2");
        EXPECT(refused != nullptr);
        EXPECT(!refused->action.permitted);
        EXPECT(Contains(refused->action.refusalReasonEn, "effects"));
        EXPECT(refused->outcomeUnknown);
        EXPECT(refused->operationBlocked);
        EXPECT(Contains(refused->uncertaintyReasonEn, "not established"));
        CheckActionInvariants(view);
    }

    void TestTaskLeaseGroup()
    {
        recovery::RecoveryInputs inputs;
        inputs.projectId = "project-a";
        inputs.tasks.push_back(Task("project-a", "task-1", "BLOCKED", "three identical attempts"));
        inputs.tasks.push_back(Task("project-a", "task-2", "COMPLETED"));
        inputs.leases.push_back(Lease("project-a", "lease-1", "task-1", "UNKNOWN", "outcome unknown"));
        inputs.leases.push_back(Lease("project-a", "lease-2", "task-1", "BLOCKED"));
        inputs.leases.push_back(Lease("project-a", "lease-3", "task-2", "ACTIVE"));

        auto view = recovery::BuildRecoveryView(inputs);
        EXPECT(view.obligations.size() == 3);

        auto const* blockedTask = Find(view, recovery::RecoverySource::TaskLease, "task-1");
        EXPECT(blockedTask != nullptr);
        EXPECT(blockedTask->operationBlocked);
        EXPECT(!blockedTask->outcomeUnknown);
        EXPECT(!blockedTask->action.permitted);
        EXPECT(Contains(blockedTask->action.refusalReasonEn, "No retry"));

        auto const* unknownLease = Find(view, recovery::RecoverySource::TaskLease, "lease-1");
        EXPECT(unknownLease != nullptr);
        EXPECT(unknownLease->outcomeUnknown);
        EXPECT(unknownLease->operationBlocked);
        EXPECT(!unknownLease->action.permitted);
        EXPECT(Contains(unknownLease->uncertaintyReasonEn, "neither success nor failure"));
        EXPECT(Contains(unknownLease->action.refusalReasonEn, "effects ceased"));

        auto const* blockedLease = Find(view, recovery::RecoverySource::TaskLease, "lease-2");
        EXPECT(blockedLease != nullptr);
        EXPECT(blockedLease->operationBlocked);
        EXPECT(!blockedLease->outcomeUnknown);
        EXPECT(Contains(blockedLease->action.refusalReasonEn, "No generic retry"));

        EXPECT(Find(view, recovery::RecoverySource::TaskLease, "task-2") == nullptr);
        EXPECT(Find(view, recovery::RecoverySource::TaskLease, "lease-3") == nullptr);
        CheckActionInvariants(view);
    }

    void TestActionCenterGroup()
    {
        recovery::RecoveryInputs inputs;
        inputs.projectId = "project-a";
        inputs.actionCenterItems.push_back(ActionItem(
            "project-a", "ac-1", ActionCenterKind::ClosedProjectRestriction, "COMPLETE", "Reopen Project"));
        inputs.actionCenterItems.push_back(ActionItem(
            "project-a", "ac-2", ActionCenterKind::UnknownOutcome, "UNKNOWN_EFFECT", "Retry"));
        inputs.actionCenterItems.push_back(ActionItem(
            "project-a", "ac-3", ActionCenterKind::StorageFailure, "UNAVAILABLE_OWNER", "Retry"));
        inputs.actionCenterItems.push_back(ActionItem(
            "project-a", "ac-5", ActionCenterKind::FailedAttachment, "COMPLETE", "  retry "));
        inputs.actionCenterItems.push_back(ActionItem(
            "project-b", "ac-4", ActionCenterKind::StorageFailure, "COMPLETE", "Open"));

        auto view = recovery::BuildRecoveryView(inputs);
        EXPECT(view.obligations.size() == 4);

        auto const* permitted = Find(view, recovery::RecoverySource::ActionCenter, "ac-1");
        EXPECT(permitted != nullptr);
        EXPECT(permitted->action.permitted);
        EXPECT(permitted->action.labelEn == "Reopen Project");
        EXPECT(permitted->action.ownerCommand == "Reopen Project");

        auto const* unknown = Find(view, recovery::RecoverySource::ActionCenter, "ac-2");
        EXPECT(unknown != nullptr);
        EXPECT(unknown->outcomeUnknown);
        EXPECT(!unknown->action.permitted);
        EXPECT(unknown->action.labelEn.empty());
        bool notedRefusal = false;
        for (auto const& note : unknown->notesEn)
            if (Contains(note, "not offered")) notedRefusal = true;
        EXPECT(notedRefusal);

        auto const* unavailable = Find(view, recovery::RecoverySource::ActionCenter, "ac-3");
        EXPECT(unavailable != nullptr);
        EXPECT(!unavailable->action.permitted);
        EXPECT(Contains(unavailable->action.refusalReasonEn, "unavailable"));

        // Even an owner-recorded generic Retry is refused for an unresolved side effect.
        auto const* genericRetry = Find(view, recovery::RecoverySource::ActionCenter, "ac-5");
        EXPECT(genericRetry != nullptr);
        EXPECT(!genericRetry->action.permitted);
        EXPECT(genericRetry->action.labelEn.empty());
        EXPECT(Contains(genericRetry->action.refusalReasonEn, "generic Retry"));

        EXPECT(AnyNoteContains(view, "Action Center record(s)"));
        CheckActionInvariants(view);
    }

    void TestUnknownOutcomesAreNotRetried()
    {
        recovery::RecoveryInputs inputs;
        inputs.projectId = "project-a";
        inputs.directoryOperations.push_back(
            DirectoryOperation("project-a", "dir-u", "INTENDED", "", "PHYSICAL_OUTCOME_UNKNOWN"));
        inputs.cleanupJournal.push_back(
            CleanupEntry("project-a", "C:\\staged\\u.bin", "UNCERTAIN", "unresolved"));
        inputs.publicationJournals.push_back(Publication("project-a", "pub-u", "INTERRUPTED_UNKNOWN"));
        inputs.leases.push_back(Lease("project-a", "lease-u", "task-1", "UNKNOWN"));
        inputs.actionCenterItems.push_back(ActionItem(
            "project-a", "ac-u", ActionCenterKind::UnknownOutcome, "UNKNOWN_EFFECT", "Retry"));

        auto view = recovery::BuildRecoveryView(inputs);
        EXPECT(view.obligations.size() == 5);

        std::size_t unknownRows = 0;
        for (auto const& obligation : view.obligations)
        {
            if (!obligation.outcomeUnknown) continue;
            ++unknownRows;
            EXPECT(obligation.action.labelEn != "Retry");
            EXPECT(obligation.action.ownerCommand != "Retry");
            EXPECT(!obligation.uncertaintyReasonEn.empty());
            // UNKNOWN is never rendered as a success claim.
            EXPECT(!Contains(obligation.uncertaintyReasonEn, "completed successfully"));
        }
        EXPECT(unknownRows == 5);
        CheckActionInvariants(view);
    }

    void TestBlockedAndUnknownAreIndependent()
    {
        recovery::RecoveryInputs inputs;
        inputs.projectId = "project-a";
        inputs.tasks.push_back(Task("project-a", "task-1", "BLOCKED", "known failure signature"));
        inputs.leases.push_back(Lease("project-a", "lease-1", "task-1", "UNKNOWN"));

        auto blockedHandoff = Handoff("project-a", "handoff-1", "BLOCKED");
        blockedHandoff.sourceLeasesFenced = true;
        blockedHandoff.sourceRetiredByGateway = true;
        blockedHandoff.sourceEffectsCeased = false;
        inputs.handoffs.push_back(blockedHandoff);

        auto view = recovery::BuildRecoveryView(inputs);

        auto const* task = Find(view, recovery::RecoverySource::TaskLease, "task-1");
        EXPECT(task != nullptr);
        EXPECT(task->operationBlocked);
        EXPECT(!task->outcomeUnknown);

        auto const* lease = Find(view, recovery::RecoverySource::TaskLease, "lease-1");
        EXPECT(lease != nullptr);
        EXPECT(lease->operationBlocked);
        EXPECT(lease->outcomeUnknown);

        auto const* handoff = Find(view, recovery::RecoverySource::Handoff, "handoff-1");
        EXPECT(handoff != nullptr);
        EXPECT(handoff->operationBlocked);
        EXPECT(handoff->outcomeUnknown);
    }

    void TestProjectIsolation()
    {
        recovery::RecoveryInputs inputs;
        inputs.projectId = "project-a";
        inputs.directoryOperations.push_back(DirectoryOperation("project-a", "dir-a", "INTENDED", "", ""));
        inputs.directoryOperations.push_back(DirectoryOperation("project-b", "dir-b", "INTENDED", "", ""));
        inputs.cleanupJournal.push_back(CleanupEntry("project-a", "C:\\staged\\a.bin", "PENDING", "a"));
        inputs.cleanupJournal.push_back(CleanupEntry("project-b", "C:\\staged\\b.bin", "PENDING", "b"));
        inputs.cleanupRecoveryOutcomes.push_back(
            CleanupOutcome("project-a", "C:\\staged\\a.bin", "UNCERTAIN", false, false, "a"));
        inputs.cleanupRecoveryOutcomes.push_back(
            CleanupOutcome("project-b", "C:\\staged\\b.bin", "UNCERTAIN", false, false, "b"));
        inputs.publicationJournals.push_back(Publication("project-a", "pub-a", "COMMITTING"));
        inputs.publicationJournals.push_back(Publication("project-b", "pub-b", "COMMITTING"));
        inputs.handoffs.push_back(Handoff("project-a", "handoff-a", "BLOCKED"));
        inputs.handoffs.push_back(Handoff("project-b", "handoff-b", "BLOCKED"));
        inputs.tasks.push_back(Task("project-a", "task-a", "BLOCKED"));
        inputs.tasks.push_back(Task("project-b", "task-b", "BLOCKED"));
        inputs.leases.push_back(Lease("project-a", "lease-a", "task-a", "UNKNOWN"));
        inputs.leases.push_back(Lease("project-b", "lease-b", "task-b", "UNKNOWN"));
        inputs.actionCenterItems.push_back(ActionItem(
            "project-a", "ac-a", ActionCenterKind::ClosedProjectRestriction, "COMPLETE", "Reopen Project"));
        inputs.actionCenterItems.push_back(ActionItem(
            "project-b", "ac-b", ActionCenterKind::ClosedProjectRestriction, "COMPLETE", "Reopen Project"));

        auto view = recovery::BuildRecoveryView(inputs);
        EXPECT(view.projectId == "project-a");
        EXPECT(view.obligations.size() == 7);
        for (auto const& obligation : view.obligations)
        {
            EXPECT(obligation.projectId == "project-a");
            EXPECT(obligation.operationId.find("-b") == std::string::npos);
        }
        EXPECT(AnyNoteContains(view, "another project"));

        // No project identity: nothing is shown and absence is stated.
        recovery::RecoveryInputs none;
        auto empty = recovery::BuildRecoveryView(none);
        EXPECT(empty.obligations.empty());
        EXPECT(!empty.complete);
        EXPECT(!empty.notesEn.empty());
        EXPECT(Contains(empty.notesEn[0], "No project identity"));
    }

    void ReverseAll(recovery::RecoveryInputs& inputs)
    {
        std::reverse(inputs.directoryOperations.begin(), inputs.directoryOperations.end());
        std::reverse(inputs.cleanupJournal.begin(), inputs.cleanupJournal.end());
        std::reverse(inputs.cleanupRecoveryOutcomes.begin(), inputs.cleanupRecoveryOutcomes.end());
        std::reverse(inputs.publicationJournals.begin(), inputs.publicationJournals.end());
        std::reverse(inputs.handoffs.begin(), inputs.handoffs.end());
        std::reverse(inputs.tasks.begin(), inputs.tasks.end());
        std::reverse(inputs.leases.begin(), inputs.leases.end());
        std::reverse(inputs.actionCenterItems.begin(), inputs.actionCenterItems.end());
    }

    recovery::RecoveryInputs RichInputs()
    {
        recovery::RecoveryInputs inputs;
        inputs.projectId = "project-a";
        inputs.nowActiveMs = 5000;
        inputs.directoryOperations.push_back(
            DirectoryOperation("project-a", "dir-1", "INTENDED", "", "PHYSICAL_OUTCOME_UNKNOWN"));
        inputs.directoryOperations.push_back(
            DirectoryOperation("project-a", "dir-2", "CREATED", "folder-identity-2", ""));
        inputs.cleanupJournal.push_back(
            CleanupEntry("project-a", "C:\\staged\\a.bin", "PENDING", "intent recorded"));
        inputs.cleanupRecoveryOutcomes.push_back(
            CleanupOutcome("project-a", "C:\\staged\\a.bin", "UNCERTAIN", false, false, "could not observe"));
        inputs.cleanupJournal.push_back(
            CleanupEntry("project-a", "C:\\staged\\b.bin", "FAILED", "removal attempt threw"));
        inputs.publicationJournals.push_back(Publication("project-a", "pub-1", "COMMITTING"));
        inputs.publicationJournals.push_back(Publication("project-a", "pub-2", "CONFLICT_DETECTED"));
        auto handoff = Handoff("project-a", "handoff-1", "BLOCKED");
        handoff.sourceLeasesFenced = true;
        handoff.sourceRetiredByGateway = true;
        handoff.sourceEffectsCeased = false;
        handoff.deadlineActiveMs = 4000;
        inputs.handoffs.push_back(handoff);
        inputs.handoffs.push_back(Handoff("project-a", "handoff-2", "AWAITING_SUCCESSOR"));
        inputs.tasks.push_back(Task("project-a", "task-1", "BLOCKED", "same failure signature"));
        inputs.tasks.push_back(Task("project-a", "task-2", "FAILED", "validation failed"));
        inputs.leases.push_back(Lease("project-a", "lease-1", "task-1", "UNKNOWN", "outcome unknown"));
        inputs.leases.push_back(Lease("project-a", "lease-2", "task-1", "BLOCKED"));
        inputs.actionCenterItems.push_back(ActionItem(
            "project-a", "ac-1", ActionCenterKind::UnknownOutcome, "UNKNOWN_EFFECT", "Retry"));
        inputs.actionCenterItems.push_back(ActionItem(
            "project-a", "ac-2", ActionCenterKind::ClosedProjectRestriction, "COMPLETE", "Reopen Project"));
        return inputs;
    }

    void TestDeterministicUnderReordering()
    {
        recovery::RecoveryInputs inputs = RichInputs();
        std::string const handoffStateBefore = inputs.handoffs[0].state;
        std::string const leaseStateBefore = inputs.leases[0].state;
        std::size_t const taskCountBefore = inputs.tasks.size();

        auto first = recovery::BuildRecoveryView(inputs);
        auto const firstRows = recovery::AccessibleLinearRows(first);
        CheckActionInvariants(first);

        // The projection mutates nothing: every input is unchanged.
        EXPECT(inputs.handoffs[0].state == handoffStateBefore);
        EXPECT(inputs.leases[0].state == leaseStateBefore);
        EXPECT(inputs.tasks.size() == taskCountBefore);

        ReverseAll(inputs);
        auto second = recovery::BuildRecoveryView(inputs);
        auto const secondRows = recovery::AccessibleLinearRows(second);
        CheckActionInvariants(second);

        EXPECT(firstRows == secondRows);
        EXPECT(first.totalObligations == second.totalObligations);
        EXPECT(first.notesEn == second.notesEn);
    }

    void TestBoundedOutput()
    {
        recovery::RecoveryInputs inputs;
        inputs.projectId = "project-a";
        for (int i = 0; i < 10; ++i)
            inputs.actionCenterItems.push_back(ActionItem(
                "project-a", "ac-" + std::to_string(i), ActionCenterKind::ClosedProjectRestriction,
                "COMPLETE", "Reopen Project"));

        inputs.maxObligations = 3;
        auto bounded = recovery::BuildRecoveryView(inputs);
        EXPECT(bounded.obligations.size() == 3);
        EXPECT(bounded.totalObligations == 10);
        EXPECT(bounded.truncated);
        EXPECT(AnyNoteContains(bounded, "recovery obligation row(s) are shown"));
        EXPECT(AnyNoteContains(bounded, "incomplete"));

        inputs.maxObligations = 0; // zero selects the default bound
        auto unbounded = recovery::BuildRecoveryView(inputs);
        EXPECT(unbounded.obligations.size() == 10);
        EXPECT(unbounded.totalObligations == 10);
        EXPECT(!unbounded.truncated);
    }

    void TestEmptyInputsStateAbsence()
    {
        recovery::RecoveryInputs inputs;
        inputs.projectId = "project-a";
        auto view = recovery::BuildRecoveryView(inputs);
        EXPECT(view.obligations.empty());
        EXPECT(view.complete);
        EXPECT(AnyNoteContains(view, "No recovery obligations are recorded"));

        inputs.actionCenterComplete = false;
        view = recovery::BuildRecoveryView(inputs);
        EXPECT(view.obligations.empty());
        EXPECT(!view.complete);
        EXPECT(AnyNoteContains(view, "incomplete"));

        inputs.actionCenterComplete = true;
        inputs.actionCenterOwnerUnavailable = true;
        view = recovery::BuildRecoveryView(inputs);
        EXPECT(!view.complete);
        EXPECT(AnyNoteContains(view, "owner was unavailable"));
    }
} // namespace

int main()
{
    std::cout << "UXE-10 Recovery Inspector projection suite\n";
    RunTest("R-01", "directory operation group", TestDirectoryOperationGroup);
    RunTest("R-02", "cleanup journal group", TestCleanupJournalGroup);
    RunTest("R-03", "publication journal group", TestPublicationJournalGroup);
    RunTest("R-04", "handoff group", TestHandoffGroup);
    RunTest("R-05", "task and lease group", TestTaskLeaseGroup);
    RunTest("R-06", "Action Center item group", TestActionCenterGroup);
    RunTest("R-07", "UNKNOWN outcomes are not converted to retries", TestUnknownOutcomesAreNotRetried);
    RunTest("R-08", "BLOCKED and UNKNOWN are independent", TestBlockedAndUnknownAreIndependent);
    RunTest("R-09", "project isolation and unattributed records", TestProjectIsolation);
    RunTest("R-10", "determinism under input reordering", TestDeterministicUnderReordering);
    RunTest("R-11", "bounded output", TestBoundedOutput);
    RunTest("R-12", "empty input states absence", TestEmptyInputsStateAbsence);

    std::cout << "\n" << gPassed << " passed, " << gFailures.size() << " failed\n";
    for (auto const& failure : gFailures) std::cout << "  FAILED " << failure << "\n";
    return gFailures.empty() ? 0 : 1;
}
