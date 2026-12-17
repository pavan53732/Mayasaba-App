#pragma once
// UXE-07 Evidence Timeline projection.
//
// Answers "why did this happen?" for one request/task/operation by projecting
// the authoritative records that actually exist into the seven-step
// progression the UX contract names:
//   1 user contribution persisted
//   2 interpretation and authorized scope established
//   3 relevant decision/approval recorded
//   4 work attempt and agent participation observed
//   5 validation executed
//   6 publication outcome established
//   7 final certification or unresolved blocker recorded
//
// It is a read-only projection: no query, no mutation, no authority. A step
// with no record is shown as MISSING or UNAVAILABLE - never skipped silently
// and never narrated from agent prose. Observation time, event time and commit
// time are kept distinct because they answer different questions.

#include "Storage.h"

#include <string>
#include <vector>

namespace mayasaba::ui
{
    struct EvidenceTimelineStep
    {
        int ordinal{0};
        std::string name;
        // PRESENT | MISSING | UNAVAILABLE | UNKNOWN | SUPERSEDED
        std::string state;
        // The owner service that would hold this record.
        std::string owner;
        std::string recordId;
        // What the record says, bounded and English-labelled.
        std::string detail;
        // Recorded timestamps, kept distinct and never synthesized.
        std::string eventTimeUtc;
        std::string observedTimeUtc;
        std::string commitTimeUtc;
        // A reader may open the owning record for this step.
        bool sourceLinked{false};
    };

    struct EvidenceTimelineView
    {
        std::string projectId;
        std::string subjectId;
        std::string summaryEn;
        std::vector<EvidenceTimelineStep> steps;
        // True only when every step is PRESENT.
        bool complete{false};
        // The first step that prevents completion, empty when complete.
        std::string blockedAtStep;
    };

    // Everything the projection may read. Each pointer is absent when the
    // caller did not load that record; absent is not empty.
    struct EvidenceTimelineInputs
    {
        std::string projectId;
        std::string subjectId;
        Contribution const* contribution{nullptr};
        WorkRequestStorageRecord const* workRequest{nullptr};
        DecisionStorageRecord const* decision{nullptr};
        TaskRecord const* task{nullptr};
        LeaseRecord const* lease{nullptr};
        std::vector<ValidationVerdictStorageRecord> const* validations{nullptr};
        PublicationJournalStorageRecord const* publication{nullptr};
        DeliverySummaryStorageRecord const* delivery{nullptr};
        std::vector<EvidenceManifestStorageRecord> const* evidence{nullptr};
        // A recorded blocker that prevents certification, if any.
        std::string blockingReasonEn;
        std::string blockingOwner;
    };

    namespace detail
    {
        inline std::string BoundText(std::string const& text, std::size_t limit = 600)
        {
            if (text.size() <= limit) return text;
            // A raw byte cut can split a UTF-8 sequence and emit invalid UTF-8.
            // Back off to the last complete code point before adding the marker.
            std::size_t cut = limit;
            while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80)
            {
                --cut;
            }
            return text.substr(0, cut) + "... [truncated]";
        }
    }

    inline EvidenceTimelineView ProjectEvidenceTimeline(EvidenceTimelineInputs const& in)
    {
        using detail::BoundText;
        EvidenceTimelineView view;
        view.projectId = in.projectId;
        view.subjectId = in.subjectId;

        auto add = [&view](int ordinal, std::string name, std::string state,
                           std::string owner, std::string recordId, std::string detail,
                           std::string eventTime = {}, std::string observedTime = {},
                           std::string commitTime = {}) {
            EvidenceTimelineStep step;
            step.ordinal = ordinal;
            step.name = std::move(name);
            step.state = std::move(state);
            step.owner = std::move(owner);
            step.recordId = std::move(recordId);
            step.detail = BoundText(detail);
            step.eventTimeUtc = std::move(eventTime);
            step.observedTimeUtc = std::move(observedTime);
            step.commitTimeUtc = std::move(commitTime);
            step.sourceLinked = !step.recordId.empty();
            view.steps.push_back(std::move(step));
        };

        // 1. The user's contribution is immutable and persisted by its owner.
        if (in.contribution)
        {
            add(1, "User contribution persisted", "PRESENT", "Message/Contribution service",
                in.contribution->submissionId,
                "Saved user message of " + std::to_string(in.contribution->body.size()) + " characters.",
                {}, {}, in.contribution->createdAt);
        }
        else
        {
            add(1, "User contribution persisted", "MISSING", "Message/Contribution service", "",
                "No saved contribution was loaded for this subject.");
        }

        // 2. Authorized scope comes from the work-request authority.
        if (in.workRequest)
        {
            add(2, "Authorized scope established", "PRESENT", "Work-request authority service",
                in.workRequest->workRequestId,
                "Request status '" + in.workRequest->status + "' for operation " +
                    (in.workRequest->operationId.empty() ? "(not recorded)" : in.workRequest->operationId) + ".",
                in.workRequest->createdAtUtc, {}, {});
        }
        else
        {
            add(2, "Authorized scope established", "MISSING", "Work-request authority service", "",
                "No work-request record was loaded; scope is not established by this view.");
        }

        // 3. A binding decision or approval, when one was required.
        if (in.decision)
        {
            add(3, "Decision or approval recorded", "PRESENT", "Decision service",
                in.decision->decisionId,
                "Decision '" + in.decision->disposition + "' on: " + BoundText(in.decision->question, 200),
                in.decision->createdAtUtc, {}, {});
        }
        else
        {
            add(3, "Decision or approval recorded", "UNAVAILABLE", "Decision service", "",
                "No binding decision was loaded. A path that needed none records none; this view cannot tell which.");
        }

        // 4. Work attempt and observed agent participation.
        if (in.task)
        {
            std::string detail = "Task '" + in.task->state + "' assigned to " +
                                 (in.task->assignedCli.empty() ? "(unassigned)" : in.task->assignedCli) +
                                 ", attempt " + std::to_string(in.task->attemptSequence) + ".";
            if (in.lease)
                detail += " Lease '" + in.lease->state + "' held by " + in.lease->cliKey + ".";
            add(4, "Work attempt observed", "PRESENT", "Task/DAG Engine", in.task->taskId, detail,
                in.task->createdAtUtc, {}, in.task->updatedAtUtc);
        }
        else
        {
            add(4, "Work attempt observed", "MISSING", "Task/DAG Engine", "",
                "No task record was loaded.");
        }

        // 5. Validation actually executed (a verdict, not a claim).
        if (in.validations && !in.validations->empty())
        {
            std::size_t passed = 0;
            for (auto const& verdict : *in.validations)
                if (verdict.allBlockingPassed) ++passed;
            add(5, "Validation executed", "PRESENT", "Validation/Repair Engine",
                (*in.validations).front().taskId,
                std::to_string(passed) + " of " + std::to_string(in.validations->size()) +
                    " recorded validation verdict(s) passed.",
                {}, {}, (*in.validations).front().createdAtUtc);
        }
        else
        {
            add(5, "Validation executed", "MISSING", "Validation/Repair Engine", "",
                "No validation verdict was loaded; work is uncertified without one.");
        }

        // 6. Publication outcome.
        if (in.publication)
        {
            add(6, "Publication outcome established", "PRESENT", "Workspace Manager",
                in.publication->publicationId,
                "Publication state '" + in.publication->state + "'.",
                {}, {}, in.publication->updatedAtUtc);
        }
        else
        {
            add(6, "Publication outcome established", "MISSING", "Workspace Manager", "",
                "No publication journal was loaded.");
        }

        // 7. Certification or the unresolved blocker - never both.
        if (!in.blockingReasonEn.empty())
        {
            add(7, "Final certification or blocker", "UNKNOWN",
                in.blockingOwner.empty() ? "(unrecorded owner)" : in.blockingOwner, "",
                BoundText(in.blockingReasonEn));
        }
        else if (in.delivery)
        {
            add(7, "Final certification or blocker", "PRESENT", "Delivery",
                in.delivery->summaryId,
                "Delivery disposition '" + in.delivery->disposition + "'.",
                {}, {}, in.delivery->createdAtUtc);
        }
        else
        {
            add(7, "Final certification or blocker", "MISSING", "Delivery", "",
                "No delivery summary was loaded; completion is not claimed.");
        }

        view.complete = true;
        for (auto const& step : view.steps)
        {
            if (step.state != "PRESENT")
            {
                view.complete = false;
                if (view.blockedAtStep.empty()) view.blockedAtStep = std::to_string(step.ordinal) + ". " + step.name;
            }
        }

        std::size_t present = 0;
        for (auto const& step : view.steps) if (step.state == "PRESENT") ++present;
        view.summaryEn = std::to_string(present) + " of " + std::to_string(view.steps.size()) +
                         " authoritative step(s) present" +
                         (view.complete ? "; the chain is complete." : "; the chain is incomplete at " + view.blockedAtStep + ".");
        return view;
    }
}
