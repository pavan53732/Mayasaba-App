#pragma once
// UXE-05 Council Comparison projection.
//
// Projects one FULL council round into bounded, source-linked rows for a
// contextual details surface. It is a read-only projection: it queries
// nothing, mutates nothing and binds no decision. The Council Engine's records
// are the owner data; this header only decides how they are presented.
//
// Absence is stated, never inferred. A missing proposal, critique, review or
// synthesis is a row saying so - never a silently shorter list that a reader
// could mistake for a complete round. Agent prose is shown as recorded: the
// Council Engine already enforces the English-only gate on intake, and this
// projection does not re-implement that policy.

#include "AgentGateway.h"
#include "CouncilEngine.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace mayasaba::ui
{
    struct CouncilComparisonRow
    {
        // "Proposals", "Cross-critiques", "Rebuttals", "Revisions", "Synthesis",
        // "Synthesis reviews", "Outcome".
        std::string section;
        std::string label;
        std::string value;
        // Owner record identity this row describes, when there is one.
        std::string sourceId;
        // PRESENT | MISSING | INCOMPLETE | UNRESOLVED | BLOCKING
        std::string state;
    };

    struct CouncilComparisonView
    {
        bool available{false};
        std::string unavailableReasonEn;
        std::string decisionPointId;
        std::string roundId;
        std::string phaseText;
        std::string outcomeText;
        std::string contextDigest;
        std::string summaryEn;
        std::vector<CouncilComparisonRow> rows;
        // True only when all three proposals, all six directed critiques, a
        // synthesis and both non-chair synthesis reviews are recorded.
        bool structurallyComplete{false};
    };

    namespace detail
    {
        inline std::string Bound(std::string const& text, std::size_t limit = 1200)
        {
            if (text.size() <= limit) return text;
            return text.substr(0, limit) + "... [truncated " +
                   std::to_string(text.size() - limit) + " characters]";
        }

        inline std::string OrUnrecorded(std::string const& text)
        {
            return text.empty() ? std::string{ "not recorded" } : Bound(text);
        }

        // The gateway reports CLI names as wide text; the projection is UTF-8.
        inline std::string Utf8FromWide(wchar_t const* wide)
        {
            std::string out;
            for (std::size_t i = 0; wide && wide[i]; ++i)
            {
                std::uint32_t const c = static_cast<std::uint32_t>(wide[i]);
                if (c < 0x80) out.push_back(static_cast<char>(c));
                else if (c < 0x800)
                {
                    out.push_back(static_cast<char>(0xC0 | (c >> 6)));
                    out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
                }
                else if (c < 0x10000)
                {
                    out.push_back(static_cast<char>(0xE0 | (c >> 12)));
                    out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
                }
                else
                {
                    out.push_back(static_cast<char>(0xF0 | (c >> 18)));
                    out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
                }
            }
            return out;
        }

        inline std::string CliLabel(gateway::Cli cli)
        {
            return Utf8FromWide(gateway::CliDisplayName(cli));
        }
    }

    inline CouncilComparisonView ProjectCouncilRound(council::CouncilRoundRecord const& round)
    {
        using namespace council;
        using detail::Bound;
        using detail::CliLabel;
        using detail::OrUnrecorded;

        CouncilComparisonView view;
        view.available = true;
        view.decisionPointId = round.decisionPointId;
        view.roundId = round.roundId;
        view.phaseText = std::string{ CouncilRoundPhaseText(round.phase) };
        view.outcomeText = std::string{ ExternalRoundOutcomeText(round.externalOutcome) };
        view.contextDigest = round.contextDigest;

        std::vector<gateway::Cli> const order{ gateway::Cli::Hermes, gateway::Cli::KiloCode, gateway::Cli::ClaudeCode };
        auto const chair = round.roles.chairProposer;

        auto add = [&view](std::string section, std::string label, std::string value,
                           std::string source, std::string state) {
            CouncilComparisonRow row;
            row.section = std::move(section);
            row.label = std::move(label);
            row.value = std::move(value);
            row.sourceId = std::move(source);
            row.state = std::move(state);
            view.rows.push_back(std::move(row));
        };

        // ---- Proposals: exactly three slots, chair marked, absence stated. ----
        int proposalCount = 0;
        for (auto const& cli : order)
        {
            auto const it = std::find_if(round.proposals.begin(), round.proposals.end(),
                [cli](FrozenPosition const& p) { return p.cli == cli; });
            std::string const who = CliLabel(cli) + (cli == chair ? " (chair)" : "");
            if (it == round.proposals.end())
            {
                add("Proposals", who + " proposal",
                    "No frozen proposal is recorded from this CLI; the round is incomplete for this participant.",
                    "", "MISSING");
                continue;
            }
            ++proposalCount;
            add("Proposals", who + " option", OrUnrecorded(it->optionTitleEn), it->positionId, "PRESENT");
            add("Proposals", who + " rationale", OrUnrecorded(it->rationaleEn), it->positionId, "PRESENT");
            add("Proposals", who + " expected cost", OrUnrecorded(it->expectedCostEn), it->positionId, "PRESENT");
            add("Proposals", who + " risks", OrUnrecorded(it->risksEn), it->positionId, "PRESENT");
            add("Proposals", who + " reversibility", OrUnrecorded(it->reversibilityEn), it->positionId, "PRESENT");
            add("Proposals", who + " claims", std::to_string(it->claims.size()) + " recorded claim(s)",
                it->positionId, "PRESENT");
            add("Proposals", who + " digest", OrUnrecorded(it->positionDigest), it->positionId, "PRESENT");
        }

        // ---- Six directed critiques, each agent critiquing both peers. ----
        int critiqueCount = 0;
        for (int slotIndex = 0; slotIndex < 6; ++slotIndex)
        {
            auto const slot = static_cast<CritiqueSlot>(slotIndex);
            auto const endpoints = CritiqueSlotEndpoints(slot);
            std::string const label = CliLabel(endpoints.first) + " critiques " + CliLabel(endpoints.second);

            auto const it = std::find_if(round.critiques.begin(), round.critiques.end(),
                [slot](CritiqueRecord const& c) { return c.slot == slot; });
            if (it == round.critiques.end())
            {
                add("Cross-critiques", label, "No critique is recorded for this directed pair.",
                    "", "MISSING");
                continue;
            }
            ++critiqueCount;
            add("Cross-critiques", label, OrUnrecorded(it->summaryEn), it->critiqueId, "PRESENT");
            add("Cross-critiques", label + " failure condition",
                OrUnrecorded(it->failureConditionEn), it->critiqueId, "PRESENT");
            add("Cross-critiques", label + " falsifiable check",
                OrUnrecorded(it->falsifiableCheckEn), it->critiqueId, "PRESENT");
            // The disposition is owned by the chair's coverage matrix; when the
            // synthesis does not exist yet it is simply not recorded.
            std::string dispositionText = "not recorded";
            if (round.synthesis)
            {
                for (auto const& coverage : round.synthesis->coverageMatrix)
                {
                    if (coverage.critiqueId == it->critiqueId)
                        dispositionText = CritiqueDispositionText(coverage.disposition);
                }
            }
            add("Cross-critiques", label + " disposition",
                dispositionText,
                it->critiqueId, it->blocksPositiveResult ? "BLOCKING" : "PRESENT");
        }

        // ---- Rebuttals and immutable revisions. ----
        for (auto const& rebuttal : round.rebuttals)
        {
            add("Rebuttals", CliLabel(rebuttal.authorCli) + " rebuttal",
                OrUnrecorded(rebuttal.rebuttalEn), rebuttal.rebuttalId, "PRESENT");
            add("Rebuttals", CliLabel(rebuttal.authorCli) + " successor revision",
                rebuttal.successorRevisionId.empty() ? "none (position unchanged)"
                                                    : rebuttal.successorRevisionId,
                rebuttal.rebuttalId, "PRESENT");
        }
        for (auto const& revision : round.revisions)
        {
            add("Revisions", CliLabel(revision.authorCli) + " revision of " +
                    (revision.predecessorPositionId.empty() ? "an unrecorded predecessor"
                                                           : revision.predecessorPositionId),
                OrUnrecorded(revision.rationaleEn), revision.revisionId, "PRESENT");
        }

        // ---- Synthesis and its mandatory reviews. ----
        bool const hasSynthesis = round.synthesis.has_value();
        if (!hasSynthesis)
        {
            add("Synthesis", "Chair synthesis", "No synthesis is recorded for this round.", "", "MISSING");
        }
        else
        {
            auto const& synthesis = *round.synthesis;
            add("Synthesis", "Chair", CliLabel(synthesis.chairCli), synthesis.synthesisId, "PRESENT");
            add("Synthesis", "Summary", OrUnrecorded(synthesis.summaryEn), synthesis.synthesisId, "PRESENT");
            add("Synthesis", "Rationale", OrUnrecorded(synthesis.rationaleEn), synthesis.synthesisId, "PRESENT");
            add("Synthesis", "Proposed resolution", OrUnrecorded(synthesis.proposedResolutionEn),
                synthesis.synthesisId, "PRESENT");
            add("Synthesis", "Revision", std::to_string(synthesis.revisionNumber), synthesis.synthesisId, "PRESENT");
            for (auto const& coverage : synthesis.coverageMatrix)
            {
                auto const endpoints = CritiqueSlotEndpoints(coverage.slot);
                add("Synthesis", "Coverage " + CliLabel(endpoints.first) + " to " + CliLabel(endpoints.second),
                    std::string{ CritiqueDispositionText(coverage.disposition) },
                    coverage.critiqueId,
                    coverage.disposition == CritiqueDisposition::UnresolvedChallenge ? "UNRESOLVED" : "PRESENT");
            }
            add("Synthesis", "Shared assumptions challenged",
                std::to_string(synthesis.sharedAssumptionChallengeIds.size()) + " recorded challenge(s)",
                synthesis.synthesisId, "PRESENT");
        }

        int reviewCount = 0;
        for (auto const& cli : order)
        {
            if (cli == chair) continue;
            auto const it = std::find_if(round.synthesisReviews.begin(), round.synthesisReviews.end(),
                [cli](SynthesisReviewProof const& r) { return r.reviewerCli == cli; });
            if (it == round.synthesisReviews.end())
            {
                add("Synthesis reviews", CliLabel(cli) + " review",
                    "No review of the exact synthesis is recorded from this non-chair CLI.", "", "MISSING");
                continue;
            }
            ++reviewCount;
            add("Synthesis reviews", CliLabel(cli) + " review",
                std::string{ "disposition: " } +
                    (it->disposition == SynthesisReviewDisposition::Accept ? "ACCEPT"
                     : it->disposition == SynthesisReviewDisposition::RequestRevision ? "REQUEST REVISION"
                     : "BLOCK") +
                    (it->notesEn.empty() ? "" : "; " + Bound(it->notesEn)),
                it->reviewId, "PRESENT");
        }

        // ---- Outcome ----
        add("Outcome", "Phase", view.phaseText, round.roundId, "PRESENT");
        add("Outcome", "External outcome", view.outcomeText, round.roundId, "PRESENT");
        if (!round.blockedReasonEn.empty())
        {
            add("Outcome", "Blocked reason", Bound(round.blockedReasonEn), round.roundId, "BLOCKING");
        }
        add("Outcome", "Frozen proposal digest",
            round.frozenProposalDigest.empty() ? "not frozen yet" : round.frozenProposalDigest,
            round.roundId, round.frozenProposalDigest.empty() ? "INCOMPLETE" : "PRESENT");

        view.structurallyComplete = proposalCount == 3 && critiqueCount == 6 &&
                                    hasSynthesis && reviewCount == 2;
        view.summaryEn = "Round " + std::to_string(round.roundNumber) +
                         ": " + std::to_string(proposalCount) + "/3 proposals, " +
                         std::to_string(critiqueCount) + "/6 directed critiques, " +
                         (hasSynthesis ? "synthesis recorded" : "no synthesis") + ", " +
                         std::to_string(reviewCount) + "/2 non-chair reviews." +
                         (round.blockedReasonEn.empty() ? "" : " Blocked: " + Bound(round.blockedReasonEn, 300));
        return view;
    }
}
