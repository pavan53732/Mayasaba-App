// Tests for the UXE-07 Evidence Timeline projection.

#include "../Mayasaba/EvidenceTimelineProjection.h"

#include <iostream>
#include <string>

namespace
{
    int g_checks = 0;
    int g_failures = 0;

    void Expect(bool condition, std::string const& what)
    {
        ++g_checks;
        if (!condition)
        {
            ++g_failures;
            std::cout << "FAIL: " << what << "\n";
        }
    }

    using mayasaba::ui::EvidenceTimelineInputs;
    using mayasaba::ui::EvidenceTimelineView;

    mayasaba::ui::EvidenceTimelineStep const* Step(EvidenceTimelineView const& view, int ordinal)
    {
        for (auto const& step : view.steps)
            if (step.ordinal == ordinal) return &step;
        return nullptr;
    }

    struct Fixture
    {
        mayasaba::Contribution contribution;
        mayasaba::WorkRequestStorageRecord workRequest;
        mayasaba::DecisionStorageRecord decision;
        mayasaba::TaskRecord task;
        mayasaba::LeaseRecord lease;
        std::vector<mayasaba::ValidationVerdictStorageRecord> validations;
        mayasaba::PublicationJournalStorageRecord publication;
        mayasaba::DeliverySummaryStorageRecord delivery;
        std::vector<mayasaba::EvidenceManifestStorageRecord> evidence;

        Fixture()
        {
            contribution.submissionId = "sub-1";
            contribution.body = "Please add the feature.";
            contribution.createdAt = "2026-12-10T08:00:00.000Z";
            workRequest.workRequestId = "wr-1";
            workRequest.status = "AUTHORIZED";
            workRequest.operationId = "op-1";
            workRequest.createdAtUtc = "2026-12-10T08:01:00.000Z";
            decision.decisionId = "dec-1";
            decision.question = "Which approach?";
            decision.disposition = "BOUND";
            decision.createdAtUtc = "2026-12-10T08:02:00.000Z";
            task.taskId = "task-1";
            task.state = "COMPLETED";
            task.assignedCli = "kilo-code";
            task.attemptSequence = 2;
            task.createdAtUtc = "2026-12-10T08:03:00.000Z";
            task.updatedAtUtc = "2026-12-10T08:05:00.000Z";
            lease.leaseId = "lease-1";
            lease.state = "RELEASED";
            lease.cliKey = "kilo-code";
            mayasaba::ValidationVerdictStorageRecord verdict;
            verdict.taskId = "task-1";
            verdict.state = "PASSED";
            verdict.allBlockingPassed = true;
            verdict.createdAtUtc = "2026-12-10T08:06:00.000Z";
            validations.push_back(verdict);
            publication.publicationId = "pub-1";
            publication.state = "PUBLISHED";
            publication.updatedAtUtc = "2026-12-10T08:07:00.000Z";
            delivery.summaryId = "sum-1";
            delivery.disposition = "DELIVERED";
            delivery.createdAtUtc = "2026-12-10T08:08:00.000Z";
        }

        EvidenceTimelineInputs All() const
        {
            EvidenceTimelineInputs in;
            in.projectId = "project-1";
            in.subjectId = "sub-1";
            in.contribution = &contribution;
            in.workRequest = &workRequest;
            in.decision = &decision;
            in.task = &task;
            in.lease = &lease;
            in.validations = &validations;
            in.publication = &publication;
            in.delivery = &delivery;
            in.evidence = &evidence;
            return in;
        }
    };
}

int main()
{
    using namespace mayasaba::ui;
    Fixture const fixture;

    // 1. A fully recorded chain is complete with all seven steps present.
    {
        auto const view = ProjectEvidenceTimeline(fixture.All());
        Expect(view.steps.size() == 7, "exactly seven steps are always projected");
        Expect(view.complete, "a fully recorded chain is complete");
        Expect(view.blockedAtStep.empty(), "a complete chain has no blocked step");
        Expect(view.summaryEn.find("7 of 7") != std::string::npos, "the summary counts the present steps");
    }

    // 2. Nothing loaded: every step is stated missing/unavailable, never skipped.
    {
        EvidenceTimelineInputs in;
        in.projectId = "project-1";
        in.subjectId = "sub-1";
        auto const view = ProjectEvidenceTimeline(in);
        Expect(view.steps.size() == 7, "seven steps even with no records");
        Expect(!view.complete, "an empty chain is not complete");
        Expect(!view.blockedAtStep.empty(), "the first blocking step is named");
        Expect(Step(view, 1) && Step(view, 1)->state == "MISSING", "step 1 is missing");
        Expect(Step(view, 3) && Step(view, 3)->state == "UNAVAILABLE",
               "an unknown decision is unavailable, not missing");
        Expect(!Step(view, 1)->sourceLinked, "a missing step has no source link");
    }

    // 3. One missing owner record blocks exactly at its step.
    {
        auto in = fixture.All();
        in.decision = nullptr;
        auto const view = ProjectEvidenceTimeline(in);
        Expect(!view.complete, "a missing decision leaves the chain incomplete");
        Expect(view.blockedAtStep.rfind("3.", 0) == 0, "the chain is blocked at step 3");
        Expect(Step(view, 4)->state == "PRESENT", "later recorded steps are still shown");
    }

    // 4. A recorded blocker is an unknown outcome and overrides delivery.
    {
        auto in = fixture.All();
        in.blockingReasonEn = "Publication outcome is unresolved.";
        in.blockingOwner = "Workspace Manager";
        auto const view = ProjectEvidenceTimeline(in);
        Expect(!view.complete, "a blocker prevents completion");
        Expect(Step(view, 7)->state == "UNKNOWN", "a blocker is an unknown state, not a success");
        Expect(Step(view, 7)->owner == "Workspace Manager", "the blocker names its owner");
    }

    // 5. The view is about one subject and one project.
    {
        auto const view = ProjectEvidenceTimeline(fixture.All());
        Expect(view.projectId == "project-1" && view.subjectId == "sub-1", "identity is preserved");
    }

    // 6. Source links follow the record identity.
    {
        auto const view = ProjectEvidenceTimeline(fixture.All());
        Expect(Step(view, 1)->recordId == "sub-1" && Step(view, 1)->sourceLinked, "step 1 links its record");
        Expect(Step(view, 6)->recordId == "pub-1" && Step(view, 6)->sourceLinked, "step 6 links its record");
    }

    // 7. Long text is bounded with an explicit marker.
    {
        auto in = fixture.All();
        in.blockingReasonEn = std::string(4000, 'x');
        auto const view = ProjectEvidenceTimeline(in);
        Expect(Step(view, 7)->detail.size() < 1000, "the blocker text is bounded");
        Expect(Step(view, 7)->detail.find("[truncated]") != std::string::npos, "truncation is explicit");
    }

    // 8. Determinism.
    {
        auto const a = ProjectEvidenceTimeline(fixture.All());
        auto const b = ProjectEvidenceTimeline(fixture.All());
        Expect(a.summaryEn == b.summaryEn && a.steps.size() == b.steps.size(), "the same input gives the same view");
    }

    std::cout << "\n" << (g_failures == 0 ? "PASS" : "FAIL") << ": " << g_checks
              << " evidence-timeline checks executed, " << g_failures << " failed\n";
    return g_failures == 0 ? 0 : 1;
}
