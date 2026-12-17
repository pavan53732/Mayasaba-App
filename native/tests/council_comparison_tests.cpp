// Tests for the UXE-05 Council Comparison projection.
//
// The projection is read-only and pure, so every presentation rule is
// asserted on a hand-built owner record: absence is stated rather than
// inferred, all six directed critiques are enumerated, the chair is marked,
// both non-chair reviews are required for structural completeness, and long
// agent prose is bounded.

#include "../Mayasaba/CouncilComparisonProjection.h"

#include <iostream>
#include <set>
#include <string>
#include <utility>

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

    using mayasaba::council::CouncilRoundRecord;
    using mayasaba::gateway::Cli;

    CouncilRoundRecord CompleteRound()
    {
        using namespace mayasaba::council;
        CouncilRoundRecord round;
        round.roundId = "round-1";
        round.decisionPointId = "point-1";
        round.roundNumber = 1;
        round.phase = CouncilRoundPhase::ProposalsFrozen;
        round.contextDigest = "context-digest-1";
        round.roles.chairProposer = Cli::Hermes;
        round.frozenProposalDigest = "frozen-digest-1";

        for (auto cli : { Cli::Hermes, Cli::KiloCode, Cli::ClaudeCode })
        {
            FrozenPosition position;
            position.cli = cli;
            position.positionId = std::string{ "pos-" } + (cli == Cli::Hermes ? "h" : cli == Cli::KiloCode ? "k" : "c");
            position.optionTitleEn = "Option for a CLI";
            position.rationaleEn = "Because the evidence supports it.";
            position.expectedCostEn = "one day";
            position.risksEn = "a small risk";
            position.reversibilityEn = "reversible";
            position.positionDigest = "digest-" + position.positionId;
            round.proposals.push_back(position);
        }

        // Each critique gets the distinct directed pair its slot names. The pairs
        // are written out here rather than derived from CritiqueSlotEndpoints so
        // the fixture is not built from the code under test.
        std::pair<Cli, Cli> const directedPairs[6] = {
            { Cli::Hermes, Cli::KiloCode },   { Cli::Hermes, Cli::ClaudeCode },
            { Cli::KiloCode, Cli::Hermes },   { Cli::KiloCode, Cli::ClaudeCode },
            { Cli::ClaudeCode, Cli::Hermes }, { Cli::ClaudeCode, Cli::KiloCode },
        };
        for (int i = 0; i < 6; ++i)
        {
            CritiqueRecord critique;
            critique.slot = static_cast<CritiqueSlot>(i);
            critique.critiqueId = "crit-" + std::to_string(i);
            critique.reviewerCli = directedPairs[i].first;
            critique.targetCli = directedPairs[i].second;
            critique.targetPositionId = std::string{ "pos-" } +
                (critique.targetCli == Cli::Hermes ? "h" : critique.targetCli == Cli::KiloCode ? "k" : "c");
            critique.summaryEn = "The claim is not supported by the cited check.";
            critique.failureConditionEn = "If the check cannot fail, it proves nothing.";
            critique.falsifiableCheckEn = "Run the check against a known-bad input.";
            critique.blocksPositiveResult = (i == 2);
            round.critiques.push_back(critique);
        }

        RebuttalRecord rebuttal;
        rebuttal.rebuttalId = "reb-1";
        rebuttal.authorCli = Cli::KiloCode;
        rebuttal.rebuttalEn = "The check does fail on a bad input; see the trace.";
        round.rebuttals.push_back(rebuttal);

        PositionRevision revision;
        revision.revisionId = "rev-1";
        revision.authorCli = Cli::KiloCode;
        revision.predecessorPositionId = "pos-k";
        revision.rationaleEn = "Revised after the critique.";
        round.revisions.push_back(revision);

        SynthesisRecord synthesis;
        synthesis.synthesisId = "syn-1";
        synthesis.chairCli = Cli::Hermes;
        synthesis.summaryEn = "One position survives with a recorded trade-off.";
        synthesis.rationaleEn = "The evidence favors it.";
        synthesis.proposedResolutionEn = "Adopt the surviving position.";
        for (int i = 0; i < 6; ++i)
        {
            DirectedCritiqueCoverage coverage;
            coverage.slot = static_cast<CritiqueSlot>(i);
            coverage.critiqueId = "crit-" + std::to_string(i);
            coverage.disposition = (i == 4) ? CritiqueDisposition::UnresolvedChallenge
                                           : CritiqueDisposition::ResolvedByRevision;
            synthesis.coverageMatrix.push_back(coverage);
        }
        round.synthesis = synthesis;

        for (auto cli : { Cli::KiloCode, Cli::ClaudeCode })
        {
            SynthesisReviewProof review;
            review.reviewerCli = cli;
            review.reviewId = cli == Cli::KiloCode ? "review-k" : "review-c";
            review.disposition = SynthesisReviewDisposition::Accept;
            round.synthesisReviews.push_back(review);
        }
        return round;
    }

    bool HasRow(mayasaba::ui::CouncilComparisonView const& view,
                std::string const& section, std::string const& state)
    {
        for (auto const& row : view.rows)
            if (row.section == section && row.state == state) return true;
        return false;
    }

    int CountRows(mayasaba::ui::CouncilComparisonView const& view, std::string const& section)
    {
        int count = 0;
        for (auto const& row : view.rows)
            if (row.section == section) ++count;
        return count;
    }
}

int main()
{
    using namespace mayasaba::ui;

    // 1. A complete round is structurally complete and summarized with counts.
    {
        auto const view = ProjectCouncilRound(CompleteRound());
        Expect(view.available, "a complete round is available");
        Expect(view.structurallyComplete, "3 proposals, 6 critiques, synthesis and 2 reviews are structurally complete");
        Expect(view.summaryEn.find("3/3 proposals") != std::string::npos, "the summary counts proposals");
        Expect(view.summaryEn.find("6/6 directed critiques") != std::string::npos, "the summary counts critiques");
        Expect(view.summaryEn.find("2/2 non-chair reviews") != std::string::npos, "the summary counts reviews");
    }

    // 2. The chair is marked, and every directed pair appears exactly once.
    //    Each critique contributes exactly one row whose label is precisely the
    //    pair label ("A critiques B"); the other three rows extend it. Counting
    //    those summary rows per expected pair measures the pair set itself,
    //    which a bare row count cannot.
    {
        auto const view = ProjectCouncilRound(CompleteRound());
        using Pair = std::pair<Cli, Cli>;
        Pair const expected[6] = {
            { Cli::Hermes, Cli::KiloCode },   { Cli::Hermes, Cli::ClaudeCode },
            { Cli::KiloCode, Cli::Hermes },   { Cli::KiloCode, Cli::ClaudeCode },
            { Cli::ClaudeCode, Cli::Hermes }, { Cli::ClaudeCode, Cli::KiloCode },
        };
        auto const pairLabel = [](Pair const& pair) {
            return mayasaba::ui::detail::CliLabel(pair.first) + " critiques " +
                   mayasaba::ui::detail::CliLabel(pair.second);
        };

        for (auto const& pair : expected)
        {
            int summaryRows = 0;
            for (auto const& row : view.rows)
                if (row.section == "Cross-critiques" && row.label == pairLabel(pair)) ++summaryRows;
            Expect(summaryRows == 1, "directed pair appears exactly once: " + pairLabel(pair));
        }

        bool onlyExpectedPairs = true;
        for (auto const& row : view.rows)
        {
            if (row.section != "Cross-critiques") continue;
            bool attributed = false;
            for (auto const& pair : expected)
                if (row.label.rfind(pairLabel(pair), 0) == 0) attributed = true;
            if (!attributed) onlyExpectedPairs = false;
        }
        Expect(onlyExpectedPairs, "every cross-critique row is attributed to one of the six directed pairs");

        // The chair mark must cover the chair's proposal rows and nothing else.
        for (auto const& source : { "pos-h", "pos-k", "pos-c" })
        {
            int marked = 0;
            int proposalRows = 0;
            for (auto const& row : view.rows)
            {
                if (row.section != "Proposals" || row.sourceId != source) continue;
                ++proposalRows;
                if (row.label.find("(chair)") != std::string::npos ||
                    row.value.find("(chair)") != std::string::npos)
                    ++marked;
            }
            if (std::string{ source } == "pos-h")
                Expect(proposalRows > 0 && marked == proposalRows, "every chair proposal row is marked");
            else
                Expect(marked == 0, std::string{ "no non-chair proposal row is marked: " } + source);
        }
        Expect(CountRows(view, "Cross-critiques") == 6 * 4, "six critiques each contribute four rows");
    }

    // 3. A missing proposal is stated, never inferred.
    {
        auto round = CompleteRound();
        round.proposals.pop_back();
        auto const view = ProjectCouncilRound(round);
        Expect(!view.structurallyComplete, "a missing proposal is not structurally complete");
        Expect(HasRow(view, "Proposals", "MISSING"), "the missing proposal is stated");
        Expect(view.summaryEn.find("2/3 proposals") != std::string::npos, "the summary reports the actual count");
    }

    // 4. A missing critique and a missing review are both stated.
    {
        auto round = CompleteRound();
        round.critiques.erase(round.critiques.begin());
        round.synthesisReviews.pop_back();
        auto const view = ProjectCouncilRound(round);
        Expect(!view.structurallyComplete, "missing critique/review is not structurally complete");
        Expect(HasRow(view, "Cross-critiques", "MISSING"), "the missing critique is stated");
        Expect(HasRow(view, "Synthesis reviews", "MISSING"), "the missing non-chair review is stated");
    }

    // 5. A blocking critique and an unresolved coverage entry are preserved.
    {
        auto const view = ProjectCouncilRound(CompleteRound());
        Expect(HasRow(view, "Cross-critiques", "BLOCKING"), "a blocking critique is marked");
        Expect(HasRow(view, "Synthesis", "UNRESOLVED"), "unresolved synthesis coverage is preserved");
    }

    // 6. An unrecorded field is reported as such; long prose is bounded.
    {
        auto round = CompleteRound();
        round.proposals[0].risksEn.clear();
        round.proposals[1].rationaleEn = std::string(5000, 'x');
        auto const view = ProjectCouncilRound(round);
        bool unrecorded = false;
        bool bounded = false;
        for (auto const& row : view.rows)
        {
            if (row.value == "not recorded") unrecorded = true;
            if (row.value.find("[truncated") != std::string::npos) bounded = true;
            Expect(row.value.size() < 2000, "no projected value is unbounded");
        }
        Expect(unrecorded, "an empty owner field reads not recorded");
        Expect(bounded, "long prose is truncated with an explicit marker");
    }

    // 7. A rebuttal with no successor revision says so.
    {
        auto const view = ProjectCouncilRound(CompleteRound());
        bool saysUnchanged = false;
        for (auto const& row : view.rows)
            if (row.section == "Rebuttals" && row.value.find("none (position unchanged)") != std::string::npos)
                saysUnchanged = true;
        Expect(saysUnchanged, "a rebuttal without a revision states the position is unchanged");
    }

    std::cout << "\n" << (g_failures == 0 ? "PASS" : "FAIL") << ": " << g_checks
              << " council-comparison checks executed, " << g_failures << " failed\n";
    return g_failures == 0 ? 0 : 1;
}
