#pragma once
// UXE-10 Recovery Inspector -- read-only, project-scoped projection.
//
// One contextual view of recoverable and uncertain operations. It consumes
// records that owning services have already loaded and produces one bounded row
// group per recovery obligation: operation identity, project identity, the last
// known durable state, the last observed physical state, why the outcome is
// uncertain, the available recovery evidence, the next action the owning record
// demonstrates is permitted, and what that action would do.
//
// This header decides nothing and owns nothing:
//   - No IO, no SQLite, no WinRT, no window state, no clock. `nowActiveMs` is
//     supplied by the caller when it wants a handoff deadline evaluated; with no
//     supplied reading the deadline is reported as recorded but not evaluated.
//   - It issues no command and mutates nothing. Every input is read through a
//     const reference; a permitted action is a description of the canonical
//     owner command a UI button would invoke, never an authorization token.
//     The owner command performs its own identity, version and authorization
//     checks and may refuse.
//
// Evidence rules encoded here (AGENTS.md section 11, UXE-10):
//   - UNKNOWN is an evidence status, not a success and not a failure. It is
//     never converted into an automatic retry: no row ever offers a generic
//     "Retry" for an unresolved material side effect.
//   - BLOCKED is an operational disposition. It is tracked separately from
//     UNKNOWN, and a blocked operation can still have an unknown outcome.
//   - An action appears only when the owning record demonstrates the
//     preconditions this projection can see. Missing proof refuses the action
//     with the exact missing observation, never with a guess.
//   - Absence of a record is stated, never inferred. A settled record that was
//     filtered out is counted in a view note; a record without project identity
//     is not attributed to any project.

#include "Storage.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mayasaba::recovery
{
    // The projection must stay bounded no matter how large the store grows.
    constexpr std::size_t kMaxRecoveryObligations = 500;
    constexpr std::size_t kMaxRecoveryEvidence = 24;
    constexpr std::size_t kMaxRecoveryNotes = 8;

    enum class RecoverySource
    {
        DirectoryOperation = 0,
        CleanupJournal,
        PublicationJournal,
        Handoff,
        TaskLease,
        ActionCenter,
    };

    inline char const* RecoverySourceName(RecoverySource source) noexcept
    {
        switch (source)
        {
        case RecoverySource::DirectoryOperation: return "Directory operation";
        case RecoverySource::CleanupJournal: return "Cleanup journal";
        case RecoverySource::PublicationJournal: return "Publication journal";
        case RecoverySource::Handoff: return "Handoff";
        case RecoverySource::TaskLease: return "Task or lease";
        case RecoverySource::ActionCenter: return "Action Center item";
        default: return "Unknown source";
        }
    }

    // DirectoryOperationRecord carries no project identity of its own. A record
    // may therefore be shown only when the caller supplies the project binding
    // it read from the authoritative source; an empty projectId means "not
    // attributed", and such a record is never guessed into a project.
    struct AttributedDirectoryOperation
    {
        std::string projectId;
        DirectoryOperationRecord record;
    };

    struct RecoveryInputs
    {
        std::string projectId;

        std::vector<AttributedDirectoryOperation> directoryOperations;
        std::vector<Storage::CleanupJournalEntry> cleanupJournal;
        std::vector<Storage::CleanupRecoveryOutcome> cleanupRecoveryOutcomes;
        std::vector<PublicationJournalStorageRecord> publicationJournals;
        std::vector<HandoffStorageRecord> handoffs;
        std::vector<TaskRecord> tasks;
        std::vector<LeaseRecord> leases;
        std::vector<ActionCenterItem> actionCenterItems;

        // Mirrors ActionCenterResult::isComplete and ownerUnavailable. An
        // incomplete owner read must never be presented as a clear project.
        bool actionCenterComplete{ true };
        bool actionCenterOwnerUnavailable{ false };

        // Caller-supplied clock reading for deadline evaluation. Zero means no
        // reading was supplied and no deadline is evaluated.
        std::uint64_t nowActiveMs{ 0 };

        std::size_t maxObligations{ kMaxRecoveryObligations };
    };

    struct RecoveryEvidence
    {
        std::string labelEn;
        std::string valueEn;
    };

    // A description of the canonical owner command, never an authorization.
    struct RecoveryAction
    {
        bool permitted{ false };
        std::string labelEn;          // empty exactly when !permitted
        std::string ownerCommand;     // canonical owner command identity, empty when none
        std::string consequencesEn;   // empty exactly when !permitted
        std::string refusalReasonEn;  // non-empty exactly when !permitted
    };

    struct RecoveryObligation
    {
        RecoverySource source{ RecoverySource::DirectoryOperation };
        std::string operationId;
        std::string projectId;
        std::string sourceOwner;
        std::string sourceRecordId;
        std::string sourceRecordVersion;

        std::string durableStateEn;
        std::string physicalStateEn;
        std::string uncertaintyReasonEn;

        // UNKNOWN is an evidence status. True means the physical outcome is not
        // established by this record; it says nothing about success or failure.
        bool outcomeUnknown{ false };
        // BLOCKED is an operational disposition, tracked independently above.
        bool operationBlocked{ false };

        std::vector<RecoveryEvidence> evidence;
        RecoveryAction action;
        std::vector<std::string> notesEn;
    };

    struct RecoveryView
    {
        std::string projectId;
        std::vector<RecoveryObligation> obligations;
        std::vector<std::string> notesEn;
        bool truncated{ false };
        std::size_t totalObligations{ 0 };
        // False when an owner input was unavailable or incomplete. An empty
        // obligation list is then not proof that the project is clear.
        bool complete{ true };
    };

    namespace detail
    {
        inline char const* YesNo(bool value) noexcept { return value ? "yes" : "no"; }

        inline void AddNote(RecoveryObligation& obligation, std::string note)
        {
            if (note.empty()) return;
            if (obligation.notesEn.size() < kMaxRecoveryNotes)
                obligation.notesEn.push_back(std::move(note));
        }

        inline void AddEvidence(RecoveryObligation& obligation, std::string label, std::string value)
        {
            if (value.empty()) return;
            if (obligation.evidence.size() < kMaxRecoveryEvidence)
                obligation.evidence.push_back(RecoveryEvidence{ std::move(label), std::move(value) });
            else
                AddNote(obligation, "Additional evidence was omitted at the per-obligation bound.");
        }

        inline RecoveryAction Permit(std::string label, std::string command, std::string consequences)
        {
            RecoveryAction action;
            action.permitted = true;
            action.labelEn = std::move(label);
            action.ownerCommand = std::move(command);
            action.consequencesEn = std::move(consequences);
            return action;
        }

        inline RecoveryAction Refuse(std::string reason)
        {
            RecoveryAction action;
            action.refusalReasonEn = std::move(reason);
            return action;
        }

        inline bool IsKnownCleanupState(std::string_view state) noexcept
        {
            for (char const* known : { "PENDING", "DELETED", "ABSENT", "UNCERTAIN", "FAILED", "REPLACED", "RETAINED" })
                if (state == known) return true;
            return false;
        }

        inline bool IsSettledCleanupState(std::string_view state) noexcept
        {
            for (char const* settled : { "DELETED", "ABSENT", "REPLACED", "RETAINED" })
                if (state == settled) return true;
            return false;
        }

        inline bool IsKnownPublicationState(std::string_view state) noexcept
        {
            for (char const* known : { "INTENDED", "INTEGRATION_VERIFIED", "COMMITTING", "VERIFIED",
                                       "PUBLISHED", "ROLLED_BACK", "INTERRUPTED_UNKNOWN", "CONFLICT_DETECTED" })
                if (state == known) return true;
            return false;
        }

        inline bool IsSettledPublicationState(std::string_view state) noexcept
        {
            for (char const* settled : { "VERIFIED", "PUBLISHED", "ROLLED_BACK" })
                if (state == settled) return true;
            return false;
        }

        inline bool IsKnownHandoffState(std::string_view state) noexcept
        {
            for (char const* known : { "ABSENT", "FENCING_SOURCE", "AWAITING_SUCCESSOR", "SYNCHRONIZING",
                                       "READY_TO_RELEASE", "COMPLETED", "BLOCKED" })
                if (state == known) return true;
            return false;
        }

        inline bool IsSettledHandoffState(std::string_view state) noexcept
        {
            return state == "ABSENT" || state == "COMPLETED";
        }

        inline bool IsKnownLeaseState(std::string_view state) noexcept
        {
            for (char const* known : { "REQUESTED", "ACTIVE", "EXPIRING", "EXPIRED", "REVOKING",
                                       "REVOKED", "RELEASED", "UNKNOWN", "BLOCKED" })
                if (state == known) return true;
            return false;
        }

        inline bool IsTaskRecoveryState(std::string_view state) noexcept
        {
            return state == "BLOCKED" || state == "FAILED";
        }

        inline bool IsLeaseRecoveryState(std::string_view state) noexcept
        {
            return state == "UNKNOWN" || state == "BLOCKED";
        }

        inline std::string StateOrNotRecorded(std::string const& state)
        {
            return state.empty() ? std::string("not recorded") : state;
        }

        inline std::string CountNote(std::size_t count, char const* what, char const* tail)
        {
            return std::to_string(count) + " " + what + tail;
        }

        inline bool IsDecimalDigits(std::string const& text)
        {
            if (text.empty()) return false;
            for (unsigned char const c : text)
                if (c < '0' || c > '9') return false;
            return true;
        }

        // A generic "Retry" is never a permitted next action for an unresolved
        // material side effect, whatever an owner record happens to name. The
        // comparison is ASCII-case-insensitive with surrounding spaces trimmed;
        // a more specific owner label is left alone.
        inline bool IsGenericRetryLabel(std::string const& label)
        {
            std::size_t begin = 0;
            std::size_t end = label.size();
            while (begin < end && (label[begin] == ' ' || label[begin] == '\t')) ++begin;
            while (end > begin && (label[end - 1] == ' ' || label[end - 1] == '\t')) --end;
            std::string normalized;
            for (std::size_t i = begin; i < end; ++i)
            {
                char c = label[i];
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
                normalized.push_back(c);
            }
            return normalized == "retry";
        }

        // Compares non-negative decimal strings by value, of any length, without
        // converting them (so no record version can overflow or throw). Returns
        // false unless both sides are decimal, which makes a non-numeric version
        // equivalent to every other one and keeps the caller's order.
        inline bool IsHigherRecordVersion(std::string const& candidate, std::string const& kept)
        {
            if (!IsDecimalDigits(candidate) || !IsDecimalDigits(kept)) return false;
            auto const significant = [](std::string const& text)
            {
                std::size_t i = 0;
                while (i < text.size() && text[i] == '0') ++i;
                return text.substr(i);
            };
            std::string const c = significant(candidate);
            std::string const k = significant(kept);
            if (c.size() != k.size()) return c.size() > k.size();
            return c > k;
        }

        // Sorts the most consequential obligations first and is a total order
        // over every field that can distinguish two rows, so input order never
        // decides what the bounded view shows and two rows it considers equal
        // are byte-identical in content.
        inline bool ObligationLess(RecoveryObligation const& a, RecoveryObligation const& b)
        {
            if (a.operationBlocked != b.operationBlocked) return a.operationBlocked;
            if (a.outcomeUnknown != b.outcomeUnknown) return a.outcomeUnknown;
            if (a.source != b.source)
                return static_cast<int>(a.source) < static_cast<int>(b.source);
            if (a.operationId != b.operationId) return a.operationId < b.operationId;
            if (a.projectId != b.projectId) return a.projectId < b.projectId;
            if (a.sourceOwner != b.sourceOwner) return a.sourceOwner < b.sourceOwner;
            if (a.sourceRecordId != b.sourceRecordId) return a.sourceRecordId < b.sourceRecordId;
            if (a.sourceRecordVersion != b.sourceRecordVersion) return a.sourceRecordVersion < b.sourceRecordVersion;
            if (a.durableStateEn != b.durableStateEn) return a.durableStateEn < b.durableStateEn;
            if (a.physicalStateEn != b.physicalStateEn) return a.physicalStateEn < b.physicalStateEn;
            if (a.uncertaintyReasonEn != b.uncertaintyReasonEn)
                return a.uncertaintyReasonEn < b.uncertaintyReasonEn;
            if (a.action.permitted != b.action.permitted) return a.action.permitted;
            if (a.action.labelEn != b.action.labelEn) return a.action.labelEn < b.action.labelEn;
            if (a.action.ownerCommand != b.action.ownerCommand) return a.action.ownerCommand < b.action.ownerCommand;
            if (a.action.consequencesEn != b.action.consequencesEn)
                return a.action.consequencesEn < b.action.consequencesEn;
            if (a.action.refusalReasonEn != b.action.refusalReasonEn)
                return a.action.refusalReasonEn < b.action.refusalReasonEn;
            if (a.evidence.size() != b.evidence.size()) return a.evidence.size() < b.evidence.size();
            for (std::size_t i = 0; i < a.evidence.size(); ++i)
            {
                if (a.evidence[i].labelEn != b.evidence[i].labelEn)
                    return a.evidence[i].labelEn < b.evidence[i].labelEn;
                if (a.evidence[i].valueEn != b.evidence[i].valueEn)
                    return a.evidence[i].valueEn < b.evidence[i].valueEn;
            }
            return a.notesEn < b.notesEn;
        }
    } // namespace detail

    // ------------------------------------------------------------------
    // Directory operation
    // ------------------------------------------------------------------
    inline RecoveryObligation ProjectDirectoryOperation(AttributedDirectoryOperation const& attributed)
    {
        using namespace detail;
        auto const& record = attributed.record;

        RecoveryObligation obligation;
        obligation.source = RecoverySource::DirectoryOperation;
        obligation.operationId = record.operationId;
        obligation.projectId = attributed.projectId;
        obligation.sourceOwner = "PROJECT_SERVICE";
        obligation.sourceRecordId = record.operationId;
        obligation.durableStateEn =
            "Directory operation state: " + StateOrNotRecorded(record.state) + ".";

        AddEvidence(obligation, "Target path", record.targetPath);
        AddEvidence(obligation, "Parent path", record.parentPath);
        AddEvidence(obligation, "Folder name", record.folderName);
        AddEvidence(obligation, "Observed folder identity", record.observedIdentity);
        AddEvidence(obligation, "Recorded error", record.errorMessage);
        AddEvidence(obligation, "Created at", record.createdAt);
        AddEvidence(obligation, "Updated at", record.updatedAt);
        AddNote(obligation, "This record carries no project identity of its own; it is shown only under the "
            "project the caller attributed it to.");
        AddNote(obligation, "This record carries no record version; its updated time is the only ordering field.");

        bool const physicalOutcomeUnknown =
            record.errorMessage.find("PHYSICAL_OUTCOME_UNKNOWN") != std::string::npos;

        if (!record.observedIdentity.empty())
            obligation.physicalStateEn =
                "The last recorded observation is folder identity " + record.observedIdentity + ".";
        else
            obligation.physicalStateEn =
                "No observed folder identity is recorded; whether the folder exists on disk is not "
                "stated by this record.";

        if (record.state == "INTENDED")
        {
            obligation.operationBlocked = true;
            obligation.outcomeUnknown = physicalOutcomeUnknown || record.observedIdentity.empty();
            obligation.uncertaintyReasonEn = physicalOutcomeUnknown
                ? "The creation intent is durable but the physical outcome is recorded as UNKNOWN. "
                  "It is neither success nor failure."
                : "The creation intent is durable and no physical observation has been recorded yet.";
            obligation.action = Refuse(
                "No retry or overwrite is offered. The Project service requires an explicit selection of "
                "the existing folder; repeating the create could duplicate or adopt the wrong directory.");
        }
        else if (record.state == "CREATED")
        {
            obligation.operationBlocked = true;
            obligation.outcomeUnknown = record.observedIdentity.empty();
            obligation.uncertaintyReasonEn =
                "The folder was created and observed, but it is not bound to a project. The record "
                "requires an explicit selection before it can be adopted.";
            obligation.action = Refuse(
                "No automatic binding is offered. The Project service requires the user to select the "
                "folder explicitly; a restart never adopts a root.");
        }
        else if (record.state == "FAILED")
        {
            obligation.outcomeUnknown = physicalOutcomeUnknown;
            obligation.uncertaintyReasonEn = physicalOutcomeUnknown
                ? "The operation is recorded as FAILED, but the physical outcome is marked UNKNOWN. "
                  "A failed record is not proof that nothing happened on disk."
                : "The operation is recorded as FAILED with the recorded error. The inspector does not "
                  "retry it.";
            obligation.action = Refuse(
                "No retry is offered from this record. A new authorized folder selection is the "
                "Project service's path.");
        }
        else if (record.state == "BOUND")
        {
            obligation.uncertaintyReasonEn =
                "The operation is BOUND; this row should not be shown as a recovery obligation.";
            obligation.action = Refuse("The operation is complete.");
        }
        else
        {
            obligation.operationBlocked = true;
            obligation.outcomeUnknown = true;
            obligation.uncertaintyReasonEn =
                "The recorded directory operation state '" + record.state +
                "' is not a known state; it is treated as unresolved.";
            obligation.action = Refuse("No action is offered for an unrecognized state.");
        }
        return obligation;
    }

    // ------------------------------------------------------------------
    // Cleanup journal
    // ------------------------------------------------------------------
    inline RecoveryObligation ProjectCleanupJournal(
        Storage::CleanupJournalEntry const& entry,
        Storage::CleanupRecoveryOutcome const* outcome,
        std::size_t additionalOutcomeRows)
    {
        using namespace detail;

        RecoveryObligation obligation;
        obligation.source = RecoverySource::CleanupJournal;
        obligation.operationId = entry.stagedPath;
        obligation.projectId = entry.projectId;
        obligation.sourceOwner = "SQLITE_STORAGE";
        obligation.sourceRecordId = entry.stagedPath;
        obligation.durableStateEn = "Cleanup intent state: " + StateOrNotRecorded(entry.state) + ".";
        AddEvidence(obligation, "Staged path", entry.stagedPath);
        AddEvidence(obligation, "Recorded reason", entry.reasonEn);
        AddNote(obligation, "The cleanup journal entry records no record version; its state and reason are the "
            "available evidence.");

        bool outcomeSaysUncertain = false;
        if (outcome != nullptr)
        {
            outcomeSaysUncertain = outcome->state == "UNCERTAIN";
            AddEvidence(obligation, "Recovery outcome state", StateOrNotRecorded(outcome->state));
            AddEvidence(obligation, "Intent resolved", YesNo(outcome->resolved));
            AddEvidence(obligation, "Recovery reason", outcome->reasonEn);
            if (additionalOutcomeRows > 0)
                AddEvidence(obligation, "Additional outcome rows", std::to_string(additionalOutcomeRows));

            // bytesPresent defaults to false and is only an observation when the
            // presence probe succeeded. Reporting it as "absent" after an
            // uncertain probe would turn a failed observation into a fact.
            if (outcome->state == "ABSENT" || outcome->state == "DELETED")
                obligation.physicalStateEn =
                    "The last recovery pass observed the recorded path as absent. Which operation removed "
                    "the object is not established from the path alone.";
            else if (outcome->state == "REPLACED")
                obligation.physicalStateEn =
                    "A different object now occupies the recorded path; the current bytes were retained.";
            else if (outcome->state == "RETAINED" || (outcome->resolved && outcome->bytesPresent))
                obligation.physicalStateEn =
                    "The last recovery pass observed the bytes as present and retained them.";
            else
                obligation.physicalStateEn =
                    "The last recovery pass did not establish whether the bytes are present; the recorded "
                    "state is " + StateOrNotRecorded(outcome->state) + ".";
            if (!outcome->reasonEn.empty()) obligation.physicalStateEn += " " + outcome->reasonEn;
        }
        else
        {
            obligation.physicalStateEn =
                "No recovery outcome is recorded for this intent in the supplied records; whether the "
                "bytes are present is not stated.";
        }

        bool const unknownState = entry.state.empty() || !IsKnownCleanupState(entry.state);
        obligation.outcomeUnknown =
            entry.state == "PENDING" || entry.state == "UNCERTAIN" || outcomeSaysUncertain || unknownState;
        obligation.operationBlocked = true;

        if (entry.state == "UNCERTAIN" || outcomeSaysUncertain)
            obligation.uncertaintyReasonEn =
                "The last cleanup pass recorded UNCERTAIN: it could not establish whether the bytes were "
                "removed. UNCERTAIN is neither success nor failure.";
        else if (entry.state == "FAILED")
            obligation.uncertaintyReasonEn =
                "The last cleanup pass recorded FAILED. That is a failure of the attempt, not physical "
                "proof that no bytes remain.";
        else if (entry.state == "PENDING")
            obligation.uncertaintyReasonEn =
                "The cleanup intent is durable and no outcome has been recorded; the bytes may or may not "
                "have been removed.";
        else
            obligation.uncertaintyReasonEn =
                "The recorded cleanup state '" + entry.state + "' is not a known state; its outcome is "
                "treated as unresolved.";

        if (unknownState)
            obligation.action = Refuse(
                "The recorded cleanup state is not a known state, so no action is offered.");
        else
            obligation.action = Permit(
                "Recheck outcome",
                "RecoverInterruptedCleanups",
                "Re-observes the recorded intent and records what it finds. It deletes no bytes, performs no "
                "retry, and leaves any resolution decision to the owning layer. A reopened store reconciles "
                "these intents automatically, so this is an explicit re-check.");
        return obligation;
    }

    // ------------------------------------------------------------------
    // Publication journal
    // ------------------------------------------------------------------
    inline RecoveryObligation ProjectPublicationJournal(PublicationJournalStorageRecord const& record)
    {
        using namespace detail;

        RecoveryObligation obligation;
        obligation.source = RecoverySource::PublicationJournal;
        obligation.operationId = record.publicationId;
        obligation.projectId = record.projectId;
        obligation.sourceOwner = "WORKSPACE_MANAGER";
        obligation.sourceRecordId = record.publicationId;
        obligation.sourceRecordVersion = "fencing " + std::to_string(record.fencingVersion);
        obligation.durableStateEn =
            "Publication journal state: " + StateOrNotRecorded(record.state) +
            "; task " + StateOrNotRecorded(record.taskId) +
            ", attempt " + StateOrNotRecorded(record.attemptId) + ".";

        AddEvidence(obligation, "Journal directory", record.journalDirectory);
        AddEvidence(obligation, "Fencing version", std::to_string(record.fencingVersion));
        AddEvidence(obligation, "Created at", record.createdAtUtc);
        AddEvidence(obligation, "Updated at", record.updatedAtUtc);
        AddEvidence(obligation, "Journal payload bytes", std::to_string(record.payloadJson.size()));

        obligation.physicalStateEn =
            "The storage record holds no independent observation of the canonical files. The journal "
            "payload (" + std::to_string(record.payloadJson.size()) +
            " bytes) is the owner's durable record and is not interpreted by this projection.";

        bool const known = IsKnownPublicationState(record.state);
        if (record.state == "COMMITTING")
        {
            obligation.outcomeUnknown = true;
            obligation.operationBlocked = true;
            obligation.uncertaintyReasonEn =
                "The journal was committing when the process stopped. Canonical files may be partially "
                "written and the durable journal may not match the disk.";
            obligation.action = Permit(
                "Recheck outcome",
                "RecoverInterruptedPublication",
                "Reconciles the durable journal against the disk and rolls back or resumes. It preserves "
                "user edits, verifies hashes, and may refuse when the disk state does not match the journal.");
        }
        else if (record.state == "INTERRUPTED_UNKNOWN")
        {
            obligation.outcomeUnknown = true;
            obligation.operationBlocked = true;
            obligation.uncertaintyReasonEn =
                "The owner recorded the publication outcome as unknown. It is neither published nor "
                "rolled back, and it is never retried automatically.";
            obligation.action = Permit(
                "Recheck outcome",
                "RecoverInterruptedPublication",
                "Reconciles the durable journal against the disk and rolls back or resumes. It preserves "
                "user edits, verifies hashes, and may refuse when the disk state does not match the journal.");
        }
        else if (record.state == "INTENDED" || record.state == "INTEGRATION_VERIFIED")
        {
            obligation.outcomeUnknown = true;
            obligation.operationBlocked = true;
            obligation.uncertaintyReasonEn =
                "The journal did not reach a committed state. Staged files or backups may remain even "
                "though no canonical write is recorded as committed.";
            obligation.action = Permit(
                "Recheck outcome",
                "RecoverInterruptedPublication",
                "Reconciles the durable journal against the disk and rolls back or resumes. It preserves "
                "user edits, verifies hashes, and may refuse when the disk state does not match the journal.");
        }
        else if (record.state == "CONFLICT_DETECTED")
        {
            obligation.operationBlocked = true;
            obligation.uncertaintyReasonEn =
                "Publication stopped because a concurrent edit was detected. The user's file and the "
                "staged candidate are preserved, and the conflict detail is in the journal payload.";
            obligation.action = Refuse(
                "No automatic action is offered. The recorded conflict must be resolved by the user, and "
                "publication must never overwrite or roll back newer user edits.");
        }
        else if (IsSettledPublicationState(record.state))
        {
            obligation.uncertaintyReasonEn =
                "The publication journal is in a settled state; this row should not be shown as a recovery "
                "obligation.";
            obligation.action = Refuse("The publication is settled.");
        }
        else
        {
            obligation.outcomeUnknown = true;
            obligation.operationBlocked = true;
            obligation.uncertaintyReasonEn =
                "The recorded publication state '" + record.state +
                "' is not a known state; it is treated as unresolved.";
            obligation.action = Refuse("No action is offered for an unrecognized state.");
        }
        if (!known) AddNote(obligation, "The publication state was not one of the registered journal states.");
        return obligation;
    }

    // ------------------------------------------------------------------
    // Handoff
    // ------------------------------------------------------------------
    inline RecoveryObligation ProjectHandoff(HandoffStorageRecord const& record, std::uint64_t nowActiveMs)
    {
        using namespace detail;

        RecoveryObligation obligation;
        obligation.source = RecoverySource::Handoff;
        obligation.operationId = record.handoffId;
        obligation.projectId = record.projectId;
        obligation.sourceOwner = "ORCHESTRATOR";
        obligation.sourceRecordId = record.handoffId;
        obligation.sourceRecordVersion = std::to_string(record.recordVersion);
        obligation.durableStateEn =
            "Handoff state: " + StateOrNotRecorded(record.state) +
            "; resume target phase: " + StateOrNotRecorded(record.resumeTargetPhase) +
            "; scheduling hold active: " + std::string(YesNo(record.holdActive)) + ".";

        AddEvidence(obligation, "CLI", record.cliKey);
        AddEvidence(obligation, "Source session", record.sourceSessionId);
        AddEvidence(obligation, "Successor session", record.successorSessionId);
        AddEvidence(obligation, "Rejected successors", record.rejectedSuccessorsJson);
        AddEvidence(obligation, "Snapshot digest", record.snapshotDigest);
        AddEvidence(obligation, "Affected operations", record.affectedOperationsJson);
        AddEvidence(obligation, "Blocked error code", record.blockedErrorCode);
        AddEvidence(obligation, "Blocked message", record.blockedMessageEn);
        AddEvidence(obligation, "Updated at", record.updatedAtUtc);

        obligation.physicalStateEn =
            std::string("Source leases fenced: ") + YesNo(record.sourceLeasesFenced) +
            " (fence floor " + std::to_string(record.sourceFenceFloor) + "). " +
            "Source retired by the Gateway: " + YesNo(record.sourceRetiredByGateway) + ". " +
            "Attributable source effects ceased or revoked: " + YesNo(record.sourceEffectsCeased) + ". " +
            "Successor probed: " + YesNo(record.successorProbed) + ". " +
            "Context and barrier applied: " + YesNo(record.contextAndBarrierApplied) + ".";

        bool deadlineExpired = false;
        if (record.deadlineActiveMs > 0)
        {
            if (nowActiveMs == 0)
                obligation.physicalStateEn += " Deadline recorded at " +
                    std::to_string(record.deadlineActiveMs) + " ms; no clock reading was supplied, so expiry is not evaluated.";
            else
            {
                deadlineExpired = nowActiveMs >= record.deadlineActiveMs;
                obligation.physicalStateEn += " Deadline recorded at " +
                    std::to_string(record.deadlineActiveMs) + " ms; at the supplied reading of " +
                    std::to_string(nowActiveMs) + " ms it is " +
                    (deadlineExpired ? "expired." : "not yet reached.");
            }
        }

        bool const known = IsKnownHandoffState(record.state);
        obligation.operationBlocked = record.state == "BLOCKED" || deadlineExpired;
        obligation.outcomeUnknown =
            !known || (record.state == "BLOCKED" && !record.sourceEffectsCeased);

        if (record.state == "BLOCKED")
        {
            obligation.uncertaintyReasonEn = !record.blockedMessageEn.empty()
                ? record.blockedMessageEn
                : "The handoff is BLOCKED: required proof is missing and the Orchestrator's hold is preserved.";
            if (!record.sourceEffectsCeased)
            {
                obligation.uncertaintyReasonEn +=
                    " Whether the source session's effects have ceased is not established.";
                AddNote(obligation, "A blocked handoff can still have an UNKNOWN physical outcome. BLOCKED is "
                    "an operational disposition; it is not proof that the outcome is known.");
            }

            if (!record.sourceLeasesFenced)
                obligation.action = Refuse(
                    "The source leases are not recorded as fenced; the handoff must stay blocked.");
            else if (!record.sourceRetiredByGateway)
                obligation.action = Refuse(
                    "The Gateway has not recorded the source session as retired; the handoff must stay blocked.");
            else if (!record.sourceEffectsCeased)
                obligation.action = Refuse(
                    "Attributable source effects are not recorded as ceased or revoked. An UNKNOWN effect "
                    "outcome is never retried automatically.");
            else
                obligation.action = Permit(
                    "Resume handoff",
                    "ResumeSessionHandoff",
                    "Requests a return to awaiting a different successor. The owner rechecks the source "
                    "fence and prior-successor retirement and may refuse; no lease is transferred and no "
                    "live session is retargeted.");
        }
        else if (deadlineExpired)
        {
            obligation.uncertaintyReasonEn =
                "The handoff deadline has expired while the handoff is not complete. Expiry ends waiting; "
                "it never proves that source effects ceased.";
            obligation.action = Refuse(
                "No command is offered from an expired deadline. The Orchestrator must reconcile the "
                "handoff's external observations first.");
        }
        else if (!known)
        {
            obligation.uncertaintyReasonEn =
                "The recorded handoff state '" + record.state + "' is not a known state; it is treated as unresolved.";
            obligation.action = Refuse("No action is offered for an unrecognized state.");
        }
        else
        {
            obligation.uncertaintyReasonEn =
                "The handoff is in progress; its durable state may not match current external session state.";
            obligation.action = Refuse(
                "No command is offered while the handoff is progressing normally; the Orchestrator owns it.");
        }
        return obligation;
    }

    // ------------------------------------------------------------------
    // Task and lease
    // ------------------------------------------------------------------
    inline RecoveryObligation ProjectTask(
        TaskRecord const& task,
        std::size_t leaseRowsForTask,
        std::size_t activeLeaseRowsForTask)
    {
        using namespace detail;

        RecoveryObligation obligation;
        obligation.source = RecoverySource::TaskLease;
        obligation.operationId = task.taskId;
        obligation.projectId = task.projectId;
        obligation.sourceOwner = "TASK_DAG_ENGINE";
        obligation.sourceRecordId = task.taskId;
        obligation.sourceRecordVersion = std::to_string(task.recordVersion);
        obligation.durableStateEn =
            "Task state: " + StateOrNotRecorded(task.state) +
            "; assigned CLI: " + (task.assignedCli.empty() ? std::string("unassigned") : task.assignedCli) +
            "; attempt sequence " + std::to_string(task.attemptSequence) +
            "; active attempt " + StateOrNotRecorded(task.activeAttemptId) +
            "; active lease " + StateOrNotRecorded(task.activeLeaseId) + ".";

        AddEvidence(obligation, "Approved epoch", std::to_string(task.approvedEpoch));
        AddEvidence(obligation, "Graph revision", std::to_string(task.graphRevision));
        AddEvidence(obligation, "Contract digest", task.taskContractDigest);
        AddEvidence(obligation, "Snapshot digest", task.snapshotDigest);
        AddEvidence(obligation, "Minimum valid fencing version", std::to_string(task.minimumValidFencingVersion));
        AddEvidence(obligation, "Recorded error", task.lastErrorEn);
        AddEvidence(obligation, "Lease rows for this task", std::to_string(leaseRowsForTask));
        AddEvidence(obligation, "Active lease rows for this task", std::to_string(activeLeaseRowsForTask));
        AddEvidence(obligation, "Updated at", task.updatedAtUtc);

        obligation.physicalStateEn =
            "The task record carries no independent observation of the CLI process or of the workspace.";
        obligation.operationBlocked = task.state == "BLOCKED";
        obligation.outcomeUnknown = task.state.empty();

        if (task.state == "BLOCKED")
        {
            obligation.uncertaintyReasonEn = task.lastErrorEn.empty()
                ? "The task is BLOCKED with no recorded reason."
                : "The task is BLOCKED: " + task.lastErrorEn;
            obligation.action = Refuse(
                "No retry is offered. Retry and re-plan authority belong to the Task/DAG Engine and the "
                "Policy Engine, not to this inspector.");
        }
        else if (task.state == "FAILED")
        {
            obligation.uncertaintyReasonEn = task.lastErrorEn.empty()
                ? "The task is FAILED with no recorded reason."
                : "The task is FAILED: " + task.lastErrorEn;
            obligation.action = Refuse(
                "No retry is offered. A failed task is re-planned or re-authorized by its owners.");
        }
        else
        {
            obligation.uncertaintyReasonEn =
                "The recorded task state '" + task.state + "' is not a known recovery state; it is shown as unresolved.";
            obligation.action = Refuse("No action is offered for an unrecognized state.");
        }
        return obligation;
    }

    inline RecoveryObligation ProjectLease(LeaseRecord const& lease, std::string const& linkedTaskState)
    {
        using namespace detail;

        RecoveryObligation obligation;
        obligation.source = RecoverySource::TaskLease;
        obligation.operationId = lease.leaseId;
        obligation.projectId = lease.projectId;
        obligation.sourceOwner = "TASK_DAG_ENGINE";
        obligation.sourceRecordId = lease.leaseId;
        obligation.sourceRecordVersion = std::to_string(lease.recordVersion);
        obligation.durableStateEn =
            "Lease state: " + StateOrNotRecorded(lease.state) +
            "; task " + StateOrNotRecorded(lease.taskId) +
            " (" + (linkedTaskState.empty() ? std::string("task state not loaded") : "task state " + linkedTaskState) + ")" +
            "; attempt " + StateOrNotRecorded(lease.attemptId) +
            "; CLI " + StateOrNotRecorded(lease.cliKey) +
            "; session " + StateOrNotRecorded(lease.sessionId) + ".";

        AddEvidence(obligation, "Fencing version", std::to_string(lease.fencingVersion));
        AddEvidence(obligation, "Fenced", YesNo(lease.fenced));
        AddEvidence(obligation, "Renew count", std::to_string(lease.renewCount));
        AddEvidence(obligation, "Consumed active ms", std::to_string(lease.consumedActiveMs));
        AddEvidence(obligation, "Expires at active ms", std::to_string(lease.expiresAtActiveMs));
        AddEvidence(obligation, "Maximum expiry active ms", std::to_string(lease.maxExpiresAtActiveMs));
        AddEvidence(obligation, "Recorded error", lease.lastErrorEn);
        AddEvidence(obligation, "Updated at", lease.updatedAtUtc);

        obligation.physicalStateEn =
            "The lease record carries no independent observation of the CLI process. Fencing and expiry "
            "values are durable record fields, not proof of what the process did.";
        obligation.operationBlocked = true;

        if (lease.state == "UNKNOWN")
        {
            obligation.outcomeUnknown = true;
            obligation.uncertaintyReasonEn =
                "The lease outcome is recorded as UNKNOWN. It is neither success nor failure, and no retry "
                "is derived from it.";
            obligation.action = Refuse(
                "An UNKNOWN outcome is not proof that effects ceased. ConfirmLeaseExpired and RevokeLease "
                "both require an established effect outcome, which this record does not demonstrate.");
        }
        else if (lease.state == "BLOCKED")
        {
            obligation.uncertaintyReasonEn = lease.lastErrorEn.empty()
                ? "The lease is BLOCKED. That is an operational disposition; it does not establish the physical outcome."
                : "The lease is BLOCKED: " + lease.lastErrorEn;
            obligation.action = Refuse(
                "No generic retry is offered for an unresolved material side effect. The Task/DAG Engine "
                "must reconcile the lease outcome first.");
        }
        else
        {
            obligation.outcomeUnknown = !IsKnownLeaseState(lease.state) || lease.state.empty();
            obligation.uncertaintyReasonEn =
                "The recorded lease state '" + lease.state + "' is not a known recovery state; it is shown as unresolved.";
            obligation.action = Refuse("No action is offered for an unrecognized state.");
        }
        return obligation;
    }

    // ------------------------------------------------------------------
    // Action Center item
    // ------------------------------------------------------------------
    inline RecoveryObligation ProjectActionCenterItem(ActionCenterItem const& item)
    {
        using namespace detail;

        RecoveryObligation obligation;
        obligation.source = RecoverySource::ActionCenter;
        obligation.operationId = item.itemId;
        obligation.projectId = item.projectId;
        obligation.sourceOwner = StateOrNotRecorded(item.sourceOwner);
        obligation.sourceRecordId = item.sourceRecordId;
        obligation.sourceRecordVersion = item.sourceRecordVersion;

        char const* kindName = "Unknown";
        switch (item.kind)
        {
        case ActionCenterKind::UnresolvedSubmission: kindName = "Unresolved submission"; break;
        case ActionCenterKind::FailedAttachment: kindName = "Failed attachment"; break;
        case ActionCenterKind::ClosedProjectRestriction: kindName = "Closed project restriction"; break;
        case ActionCenterKind::StorageFailure: kindName = "Storage failure"; break;
        case ActionCenterKind::UnknownOutcome: kindName = "Unknown outcome"; break;
        }

        obligation.durableStateEn =
            std::string("Action Center kind: ") + kindName +
            "; owner projection state: " + StateOrNotRecorded(item.state) + ".";
        obligation.physicalStateEn =
            "The owning record is described as: " + StateOrNotRecorded(item.sourceReference) + ".";
        AddEvidence(obligation, "Title", item.titleEn);
        AddEvidence(obligation, "Explanation", item.explanationEn);
        AddEvidence(obligation, "Unavailable information", item.unavailableInfo);
        AddEvidence(obligation, "Recorded available action", item.availableAction);

        obligation.uncertaintyReasonEn = !item.explanationEn.empty()
            ? item.explanationEn
            : std::string("The owning record gives no explanation for the item state.");

        bool const unknownOutcomeKind =
            item.kind == ActionCenterKind::UnknownOutcome || item.kind == ActionCenterKind::UnresolvedSubmission;
        obligation.outcomeUnknown = item.state == "UNKNOWN_EFFECT" || unknownOutcomeKind;
        obligation.operationBlocked =
            item.state == "UNKNOWN_EFFECT" || item.state == "UNAVAILABLE_OWNER" ||
            item.state == "STORAGE_FAILURE" || item.state == "PERMISSION_DENIED";

        if (item.state == "UNKNOWN_EFFECT")
        {
            obligation.uncertaintyReasonEn +=
                " The physical outcome is unknown; it is an evidence status, not a success or a failure.";
            obligation.action = Refuse(
                "The outcome is unknown, and a retry would repeat a material side effect that may already "
                "have happened. The inspector never converts UNKNOWN into an automatic retry.");
            if (!item.availableAction.empty())
                AddNote(obligation, "The Action Center records an action named '" + item.availableAction +
                    "'; it is not offered from an unknown outcome.");
        }
        else if (item.state == "PERMISSION_DENIED")
        {
            obligation.action = Refuse(
                "Permission was denied for this owner record, so no action is offered.");
        }
        else if (item.state == "UNAVAILABLE_OWNER")
        {
            obligation.action = Refuse(
                "The owning service is unavailable, so the record cannot demonstrate that any action is permitted.");
        }
        else if (item.state == "STORAGE_FAILURE")
        {
            obligation.action = Refuse(
                "Storage reported a failure for this item; the record's state is not a safe basis for an action.");
        }
        else if (obligation.outcomeUnknown)
        {
            obligation.action = Refuse(
                "The item's outcome is unknown; no action is offered until the owning service establishes it.");
            if (!item.availableAction.empty())
                AddNote(obligation, "The Action Center records an action named '" + item.availableAction +
                    "'; it is not offered from an unknown outcome.");
        }
        else if (!item.availableAction.empty())
        {
            if (IsGenericRetryLabel(item.availableAction))
                obligation.action = Refuse(
                    "A generic Retry is never offered for an unresolved material side effect; the owner "
                    "must establish the outcome first.");
            else
                obligation.action = Permit(
                    item.availableAction,
                    item.availableAction,
                    "Invokes the Action Center's recorded owner action. The owner performs its own identity, "
                    "version and authorization checks and may refuse; opening this inspector grants nothing.");
        }
        else
        {
            obligation.action = Refuse("The owning record names no available action.");
        }
        return obligation;
    }

    // ------------------------------------------------------------------
    // The bounded view
    // ------------------------------------------------------------------
    inline RecoveryView BuildRecoveryView(RecoveryInputs const& inputs)
    {
        using namespace detail;

        RecoveryView view;
        view.projectId = inputs.projectId;
        view.complete = inputs.actionCenterComplete && !inputs.actionCenterOwnerUnavailable;

        if (inputs.projectId.empty())
        {
            view.complete = false;
            view.notesEn.push_back(
                "No project identity was supplied; no recovery obligations can be shown. An empty list here "
                "is not proof that any project is clear.");
            return view;
        }

        struct Counts
        {
            std::size_t foreign{ 0 };
            std::size_t settled{ 0 };
            std::size_t unattributed{ 0 };
        };

        Counts directoryCounts;
        Counts cleanupCounts;
        Counts publicationCounts;
        Counts handoffCounts;
        Counts taskCounts;
        Counts leaseCounts;
        Counts actionCenterCounts;

        std::vector<RecoveryObligation> obligations;

        // ---- Directory operations -------------------------------------
        for (auto const& attributed : inputs.directoryOperations)
        {
            if (attributed.projectId.empty()) { ++directoryCounts.unattributed; continue; }
            if (attributed.projectId != inputs.projectId) { ++directoryCounts.foreign; continue; }
            if (attributed.record.state == "BOUND") { ++directoryCounts.settled; continue; }
            obligations.push_back(ProjectDirectoryOperation(attributed));
        }

        // ---- Cleanup journal ------------------------------------------
        // Pair each intent with one deterministic outcome row. When several
        // rows exist for the same intent, a resolved row wins, then the
        // lexicographically first state, so input order never matters.
        {
            std::vector<Storage::CleanupRecoveryOutcome> scopedOutcomes;
            for (auto const& outcome : inputs.cleanupRecoveryOutcomes)
                if (outcome.projectId == inputs.projectId) scopedOutcomes.push_back(outcome);

            std::sort(scopedOutcomes.begin(), scopedOutcomes.end(),
                [](Storage::CleanupRecoveryOutcome const& a, Storage::CleanupRecoveryOutcome const& b)
                {
                    if (a.stagedPath != b.stagedPath) return a.stagedPath < b.stagedPath;
                    if (a.resolved != b.resolved) return a.resolved;
                    if (a.state != b.state) return a.state < b.state;
                    if (a.bytesPresent != b.bytesPresent) return a.bytesPresent;
                    return a.reasonEn < b.reasonEn;
                });

            std::vector<Storage::CleanupJournalEntry> scopedJournal;
            for (auto const& entry : inputs.cleanupJournal)
            {
                if (entry.projectId != inputs.projectId) { ++cleanupCounts.foreign; continue; }
                if (IsSettledCleanupState(entry.state)) { ++cleanupCounts.settled; continue; }
                scopedJournal.push_back(entry);
            }

            for (auto const& entry : scopedJournal)
            {
                Storage::CleanupRecoveryOutcome const* first = nullptr;
                std::size_t matches = 0;
                for (auto const& outcome : scopedOutcomes)
                {
                    if (outcome.stagedPath != entry.stagedPath) continue;
                    if (first == nullptr) first = &outcome;
                    ++matches;
                }
                obligations.push_back(ProjectCleanupJournal(
                    entry, first, matches > 1 ? matches - 1 : 0));
            }
        }

        // ---- Publication journals -------------------------------------
        for (auto const& record : inputs.publicationJournals)
        {
            if (record.projectId != inputs.projectId) { ++publicationCounts.foreign; continue; }
            if (IsSettledPublicationState(record.state)) { ++publicationCounts.settled; continue; }
            obligations.push_back(ProjectPublicationJournal(record));
        }

        // ---- Handoffs ---------------------------------------------------
        for (auto const& record : inputs.handoffs)
        {
            if (record.projectId != inputs.projectId) { ++handoffCounts.foreign; continue; }
            if (IsSettledHandoffState(record.state)) { ++handoffCounts.settled; continue; }
            obligations.push_back(ProjectHandoff(record, inputs.nowActiveMs));
        }

        // ---- Tasks and leases ------------------------------------------
        std::vector<TaskRecord> scopedTasks;
        for (auto const& task : inputs.tasks)
        {
            if (task.projectId != inputs.projectId) { ++taskCounts.foreign; continue; }
            if (!IsTaskRecoveryState(task.state)) { ++taskCounts.settled; continue; }
            scopedTasks.push_back(task);
        }
        std::vector<LeaseRecord> scopedLeases;
        for (auto const& lease : inputs.leases)
        {
            if (lease.projectId != inputs.projectId) { ++leaseCounts.foreign; continue; }
            if (!IsLeaseRecoveryState(lease.state)) { ++leaseCounts.settled; continue; }
            scopedLeases.push_back(lease);
        }

        for (auto const& task : scopedTasks)
        {
            std::size_t leaseRows = 0;
            std::size_t activeLeaseRows = 0;
            for (auto const& lease : inputs.leases)
            {
                if (lease.projectId != inputs.projectId || lease.taskId != task.taskId) continue;
                ++leaseRows;
                if (lease.state == "ACTIVE" || lease.state == "REQUESTED" ||
                    lease.state == "EXPIRING" || lease.state == "REVOKING")
                    ++activeLeaseRows;
            }
            obligations.push_back(ProjectTask(task, leaseRows, activeLeaseRows));
        }
        for (auto const& lease : scopedLeases)
        {
            std::string linkedTaskState;
            for (auto const& task : inputs.tasks)
                if (task.projectId == inputs.projectId && task.taskId == lease.taskId)
                {
                    linkedTaskState = task.state;
                    break;
                }
            obligations.push_back(ProjectLease(lease, linkedTaskState));
        }

        // ---- Action Center items ---------------------------------------
        for (auto const& item : inputs.actionCenterItems)
        {
            if (item.projectId != inputs.projectId) { ++actionCenterCounts.foreign; continue; }
            obligations.push_back(ProjectActionCenterItem(item));
        }

        // ---- Deterministic order, one row per operation identity -------
        std::sort(obligations.begin(), obligations.end(), ObligationLess);

        std::vector<RecoveryObligation> distinct;
        std::size_t duplicateRows = 0;
        std::map<std::pair<int, std::string>, std::size_t> indexByIdentity;
        for (auto& obligation : obligations)
        {
            // Identity, not adjacency: two records for one operation can sort
            // apart when their severity flags differ. A row with no operation
            // identity is never collapsed into another row.
            if (obligation.operationId.empty())
            {
                distinct.push_back(std::move(obligation));
                continue;
            }
            auto const key = std::make_pair(static_cast<int>(obligation.source), obligation.operationId);
            auto const found = indexByIdentity.find(key);
            if (found == indexByIdentity.end())
            {
                indexByIdentity.emplace(key, distinct.size());
                distinct.push_back(std::move(obligation));
            }
            else
            {
                ++duplicateRows;
                auto& kept = distinct[found->second];
                if (IsHigherRecordVersion(obligation.sourceRecordVersion, kept.sourceRecordVersion))
                    kept = std::move(obligation);
            }
        }
        obligations = std::move(distinct);

        // ---- Notes, in fixed source order -------------------------------
        auto addCounts = [](std::vector<std::string>& notes, Counts const& counts, char const* what)
        {
            if (counts.foreign > 0)
                notes.push_back(CountNote(counts.foreign, what,
                    " record(s) belonged to another project and were not shown."));
            if (counts.unattributed > 0)
                notes.push_back(CountNote(counts.unattributed, what,
                    " record(s) carried no project identity and were not shown; the record alone does not "
                    "prove which project they belong to."));
            if (counts.settled > 0)
                notes.push_back(CountNote(counts.settled, what,
                    " record(s) were in a settled or non-recovery state and were not shown."));
        };

        addCounts(view.notesEn, directoryCounts, "directory operation");
        addCounts(view.notesEn, cleanupCounts, "cleanup journal");
        addCounts(view.notesEn, publicationCounts, "publication journal");
        addCounts(view.notesEn, handoffCounts, "handoff");
        addCounts(view.notesEn, taskCounts, "task");
        addCounts(view.notesEn, leaseCounts, "lease");
        addCounts(view.notesEn, actionCenterCounts, "Action Center");

        if (inputs.actionCenterOwnerUnavailable)
            view.notesEn.push_back(
                "The Action Center owner was unavailable, so this view is incomplete and an empty list is "
                "not proof that the project is clear.");
        else if (!inputs.actionCenterComplete)
            view.notesEn.push_back(
                "The Action Center read was incomplete, so this view is incomplete and an empty list is not "
                "proof that the project is clear.");

        if (duplicateRows > 0)
            view.notesEn.push_back(CountNote(duplicateRows, "duplicate recovery record(s)",
                " were superseded for their operation identity."));

        view.totalObligations = obligations.size();

        std::size_t const bound = std::min<std::size_t>(
            inputs.maxObligations == 0 ? kMaxRecoveryObligations : inputs.maxObligations,
            kMaxRecoveryObligations);
        if (obligations.size() > bound)
        {
            obligations.resize(bound);
            view.truncated = true;
            view.notesEn.push_back(
                "Only the " + std::to_string(bound) + " most consequential of " +
                std::to_string(view.totalObligations) +
                " recovery obligation row(s) are shown; this view is incomplete.");
        }

        if (obligations.empty())
            view.notesEn.push_back(
                "No recovery obligations are recorded for this project in the supplied records.");

        view.obligations = std::move(obligations);
        return view;
    }

    // ------------------------------------------------------------------
    // Accessible representation
    // ------------------------------------------------------------------
    inline std::string AccessibleObligationText(RecoveryObligation const& obligation)
    {
        std::string text;
        text += std::string(RecoverySourceName(obligation.source)) + " " +
            (obligation.operationId.empty() ? std::string("(no identity)") : obligation.operationId) + ". ";
        text += "Project " + (obligation.projectId.empty() ? std::string("(not recorded)") : obligation.projectId) + ". ";
        text += "Owner " + (obligation.sourceOwner.empty() ? std::string("(not recorded)") : obligation.sourceOwner) + ". ";
        text += "Durable state: " + obligation.durableStateEn + " ";
        text += "Physical state: " + obligation.physicalStateEn + " ";
        text += "Uncertainty: " + obligation.uncertaintyReasonEn + " ";
        text += std::string("Outcome unknown: ") + (obligation.outcomeUnknown ? "yes" : "no") + ". ";
        text += std::string("Operation blocked: ") + (obligation.operationBlocked ? "yes" : "no") + ". ";
        text += "Evidence: " + std::to_string(obligation.evidence.size()) + " item(s).";
        for (auto const& evidence : obligation.evidence)
            text += " " + evidence.labelEn + ": " + evidence.valueEn + ".";
        if (obligation.action.permitted)
            text += " Permitted action: " + obligation.action.labelEn + " (" +
                obligation.action.ownerCommand + "). " + obligation.action.consequencesEn;
        else
            text += " No action: " + obligation.action.refusalReasonEn;
        for (auto const& note : obligation.notesEn) text += " Note: " + note;
        return text;
    }

    inline std::vector<std::string> AccessibleLinearRows(RecoveryView const& view)
    {
        std::vector<std::string> lines;
        lines.reserve(view.notesEn.size() + view.obligations.size() + 1);
        for (auto const& note : view.notesEn) lines.push_back("View note: " + note);
        for (auto const& obligation : view.obligations)
            lines.push_back(AccessibleObligationText(obligation));
        if (view.obligations.empty())
            lines.push_back("No recovery obligation rows are shown.");
        return lines;
    }
} // namespace mayasaba::recovery
