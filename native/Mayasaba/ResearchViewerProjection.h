#pragma once
// UXE-08 Source-linked Research Viewer projection.
//
// Read-only: it executes no SQL, performs no IO and holds no authority. It
// projects research session and finding records that an authorized research
// operation already recorded. A finding is never inferred from a missing
// record, and a source is never shown as verified unless its citation was
// recorded verified.
//
// INDEPENDENCE RULE. Two citations that name the same origin and the same
// content hash are ONE source. Three CLIs repeating one source is agreement,
// not three independent observations. When no content hash was recorded the
// identity is weaker (origin plus path identity plus line range) and is
// described as such rather than presented as content equality.
//
// The research engine (ResearchEngine.h) produces these records through an
// authorized ResearchAssignment. This projection makes no research claim of
// its own; it only arranges recorded findings and states what the records do
// and do not establish.

#include "Storage.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace mayasaba::ui
{
    // Bounded projection output (AGENTS.md §5, §11: bounded sizes).
    constexpr std::size_t kMaxResearchViewerGroups = 64;
    constexpr std::size_t kMaxResearchViewerClaimsPerGroup = 128;
    constexpr std::size_t kMaxResearchViewerSourcesPerClaim = 64;
    constexpr std::size_t kMaxResearchViewerListEntries = 64;
    constexpr std::size_t kMaxResearchViewerTextBytes = 600;
    constexpr std::size_t kMaxResearchViewerUncertaintyBytes = 1200;

    // The three CLIs the product requires for three-agent research. A caller may
    // pass an explicit set in the inputs; this is the default.
    inline std::vector<std::string> RequiredResearchClis()
    {
        return { "hermes", "kilo-code", "claude-code" };
    }

    struct ResearchViewerSource
    {
        std::string title;
        std::string origin;
        std::string pathOrUrl;
        std::size_t startLine{ 0 };
        std::size_t endLine{ 0 };
        std::string sha256;
        // True only when at least one recorded citation of this source was
        // verified. Never inferred from agreement or from a claim being right.
        bool verified{ false };
        std::string accessedAtUtc;
        bool stale{ false };
        std::vector<std::string> attributedClis; // sorted, distinct
        int citationCount{ 0 };
        // True when more than one CLI cited this same source.
        bool repeatedAcrossClis{ false };
        // Stable identity used for deduplication.
        std::string identity;
    };

    struct ResearchViewerClaim
    {
        std::string claimEn;
        std::vector<std::string> producingClis; // sorted, distinct
        std::vector<std::string> findingIds;     // sorted
        std::vector<ResearchViewerSource> sources;
        // Distinct source identities, not the number of asserting CLIs.
        int independentSourceCount{ 0 };
        bool supported{ false };
        bool anyVerifiedSource{ false };
        bool contradicted{ false };
        // English explanation of whether the assertion count is independent.
        std::string independenceNoteEn;
    };

    struct ResearchViewerContradiction
    {
        std::string leftFindingId;
        std::string rightFindingId;
        std::string leftClaimEn;
        std::string rightClaimEn;
        // Producing CLI(s) of the finding each side names, sorted and distinct.
        // Empty when that finding is absent from the project's records: the
        // producer is never guessed from the other side.
        std::vector<std::string> leftProducingClis;
        std::vector<std::string> rightProducingClis;
        // False when the linked finding is absent: the pair is preserved as
        // unresolved rather than dropped or resolved from one side.
        bool resolved{ false };
        std::string noteEn;
    };

    struct ResearchViewerQuestionGroup
    {
        std::string sessionId;
        std::string questionId;
        std::string questionEn;
        std::string sessionState;
        std::string authorizedScopeDigest;
        std::string contextDigest;
        std::uint64_t approvedEpoch{ 0 };
        std::vector<std::string> participatingClis;
        std::vector<std::string> missingParticipants;
        // Participating CLIs that recorded no finding for this question.
        std::vector<std::string> silentParticipants;
        std::vector<ResearchViewerClaim> claims;
        std::vector<ResearchViewerContradiction> contradictions;
        std::vector<std::string> unsupportedClaims;
        std::vector<std::string> unverifiedSources;
        std::vector<std::string> staleSources;
        std::string uncertaintyEn;
        bool truncated{ false };
    };

    // Structured counts for the research sheet, computed from the projected
    // records so the UI never re-derives semantics from prose. Every field is
    // a count over distinct identities where stated, never a sum of per-claim
    // list sizes.
    struct ResearchViewerTotals
    {
        // Distinct finding ids across all claims of all groups.
        int findings{ 0 };
        // Distinct source identities across all claims of all groups; a source
        // cited by two claims counts once.
        int sources{ 0 };
        // Distinct source identities that more than one CLI cited.
        int sharedSources{ 0 };
        // Contradiction records across all groups, resolved or not.
        int contradictions{ 0 };
        // Silent-participant entries across all groups.
        int silentClis{ 0 };
        // Distinct source identities with at least one verified citation.
        int verifiedSources{ 0 };
    };

    struct ResearchViewerProjection
    {
        std::string projectId;
        std::vector<ResearchViewerQuestionGroup> groups;
        ResearchViewerTotals totals;
        // Findings whose session is not present. They are listed, never
        // inferred into a question group.
        std::vector<std::string> orphanedFindingIds;
        std::string summaryEn;
        bool complete{ false };
        bool truncated{ false };
        std::string blockedReasonEn;
    };

    struct ResearchViewerInputs
    {
        std::string projectId;
        std::vector<ResearchSessionStorageRecord> sessions;
        std::vector<ResearchFindingStorageRecord> findings;
        // Empty means RequiredResearchClis().
        std::vector<std::string> requiredClis;
    };

    namespace detail
    {
        inline std::string BoundedResearchText(std::string const& text,
                                               std::size_t limit = kMaxResearchViewerTextBytes)
        {
            if (text.size() <= limit) return text;
            if (limit <= 3) return {};
            std::size_t cut = limit - 3;
            // Never split a UTF-8 code point: a truncated label must remain
            // well-formed text, not a torn byte sequence.
            while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
            return text.substr(0, cut) + "...";
        }

        inline void SortUnique(std::vector<std::string>& values)
        {
            std::sort(values.begin(), values.end());
            values.erase(std::unique(values.begin(), values.end()), values.end());
        }

        inline std::string JoinBounded(std::vector<std::string> const& values, char separator = ',')
        {
            std::string out;
            for (std::size_t i = 0; i < values.size(); ++i)
            {
                if (i) out.push_back(separator);
                out += BoundedResearchText(values[i], 120);
            }
            return out;
        }

        // Whitespace-collapsed, ASCII-lowercased form used only to decide that
        // two claim strings are the same claim. The display text is kept as it
        // was recorded.
        inline std::string NormalizeResearchClaim(std::string_view claim)
        {
            std::string out;
            bool pendingSpace = false;
            for (char c : claim)
            {
                unsigned char const u = static_cast<unsigned char>(c);
                bool const space = u == ' ' || u == '\t' || u == '\r' || u == '\n';
                if (space)
                {
                    if (!out.empty()) pendingSpace = true;
                    continue;
                }
                if (pendingSpace)
                {
                    out.push_back(' ');
                    pendingSpace = false;
                }
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
                out.push_back(c);
            }
            return out;
        }
    }

    // Identity of one cited source for deduplication. Same origin and same
    // content hash is one source; when no hash was recorded, the identity falls
    // back to origin plus path identity plus line range and is documented as
    // weaker.
    inline std::string ResearchSourceIdentity(ResearchSourceCitation const& citation)
    {
        std::string key = citation.origin;
        key.push_back('\n');
        if (!citation.sha256.empty())
        {
            key += citation.sha256;
            return key;
        }
        key += citation.pathOrUrl;
        key.push_back('\n');
        key += std::to_string(citation.startLine);
        key.push_back('-');
        key += std::to_string(citation.endLine);
        return key;
    }

    inline ResearchViewerProjection ProjectResearchViewer(ResearchViewerInputs const& inputs)
    {
        using namespace detail;

        ResearchViewerProjection result;
        result.projectId = inputs.projectId;

        std::vector<std::string> required = inputs.requiredClis;
        if (required.empty()) required = RequiredResearchClis();
        SortUnique(required);

        // Only this project's records are ever considered. A record from
        // another project is not a partial record; it is not this project's.
        std::vector<ResearchSessionStorageRecord> sessions;
        for (auto const& session : inputs.sessions)
            if (session.projectId == inputs.projectId) sessions.push_back(session);
        std::vector<ResearchFindingStorageRecord> findings;
        for (auto const& finding : inputs.findings)
            if (finding.projectId == inputs.projectId) findings.push_back(finding);

        // The no-session explanation describes an empty project record, not a
        // healthy projection. A project with any recorded session or finding
        // must not be told that no authorized session exists.
        if (sessions.empty() && findings.empty())
            result.blockedReasonEn = "No authorized research session is recorded for this project.";

        std::sort(sessions.begin(), sessions.end(),
                  [](ResearchSessionStorageRecord const& a, ResearchSessionStorageRecord const& b)
                  {
                      if (a.questionId != b.questionId) return a.questionId < b.questionId;
                      return a.sessionId < b.sessionId;
                  });
        std::sort(findings.begin(), findings.end(),
                  [](ResearchFindingStorageRecord const& a, ResearchFindingStorageRecord const& b)
                  { return a.findingId < b.findingId; });

        std::map<std::string, std::size_t> sessionIndex;
        for (std::size_t i = 0; i < sessions.size(); ++i)
            sessionIndex.emplace(sessions[i].sessionId, i);

        for (auto const& finding : findings)
            if (sessionIndex.find(finding.sessionId) == sessionIndex.end())
                result.orphanedFindingIds.push_back(finding.findingId);
        SortUnique(result.orphanedFindingIds);
        std::size_t const orphanedFindingTotal = result.orphanedFindingIds.size();
        if (result.orphanedFindingIds.size() > kMaxResearchViewerListEntries)
        {
            result.orphanedFindingIds.resize(kMaxResearchViewerListEntries);
            result.truncated = true;
        }

        // Project-wide claim text by finding identity, so a contradiction link
        // that crosses questions can still show both recorded sides.
        std::map<std::string, std::string> claimByFinding;
        std::map<std::string, std::vector<std::string>> producersByFinding;
        for (auto const& finding : findings)
        {
            claimByFinding.emplace(finding.findingId, finding.claimEn);
            producersByFinding[finding.findingId].push_back(finding.producingCli);
        }
        for (auto& [findingId, producers] : producersByFinding)
        {
            (void)findingId;
            SortUnique(producers);
        }
        auto producersOf = [&producersByFinding](std::string const& findingId)
        {
            std::vector<std::string> producers;
            auto const it = producersByFinding.find(findingId);
            if (it != producersByFinding.end()) producers = it->second;
            return producers;
        };

        std::set<std::pair<std::string, std::string>> seenContradictions;
        bool firstBlocker = true;
        auto setBlocker = [&result, &firstBlocker](std::string const& reason)
        {
            if (firstBlocker)
            {
                result.blockedReasonEn = reason;
                firstBlocker = false;
            }
        };

        for (auto const& session : sessions)
        {
            if (result.groups.size() >= kMaxResearchViewerGroups)
            {
                result.truncated = true;
                break;
            }

            ResearchViewerQuestionGroup group;
            group.sessionId = session.sessionId;
            group.questionId = session.questionId;
            group.questionEn = BoundedResearchText(session.questionEn);
            group.sessionState = session.state;
            group.authorizedScopeDigest = session.authorizedScopeDigest;
            group.contextDigest = session.contextDigest;
            group.approvedEpoch = session.approvedEpoch;
            group.participatingClis = session.participatingClis;
            SortUnique(group.participatingClis);

            for (auto const& cli : required)
                if (std::find(group.participatingClis.begin(), group.participatingClis.end(), cli) ==
                    group.participatingClis.end())
                    group.missingParticipants.push_back(cli);

            std::vector<ResearchFindingStorageRecord const*> sessionFindings;
            for (auto const& finding : findings)
                if (finding.sessionId == session.sessionId) sessionFindings.push_back(&finding);

            // A participating CLI with no finding is a participation gap the
            // records show; it is never filled in by assuming agreement.
            for (auto const& cli : group.participatingClis)
            {
                bool produced = false;
                for (auto const* finding : sessionFindings)
                    if (finding->producingCli == cli) { produced = true; break; }
                if (!produced) group.silentParticipants.push_back(cli);
            }

            struct ClaimBuilder
            {
                std::string claimEn;
                std::vector<std::string> producingClis;
                std::vector<std::string> findingIds;
                std::vector<ResearchViewerSource> sources;
                std::map<std::string, std::size_t> sourceIndex;
                bool contradicted{ false };
                bool truncated{ false };
            };
            std::map<std::string, ClaimBuilder> builders;

            for (auto const* finding : sessionFindings)
            {
                std::string normalized = NormalizeResearchClaim(finding->claimEn);
                if (normalized.empty()) normalized = finding->claimEn;
                if (normalized.empty()) normalized = "<empty claim>";

                ClaimBuilder& builder = builders[normalized];
                if (builder.claimEn.empty()) builder.claimEn = finding->claimEn;
                builder.producingClis.push_back(finding->producingCli);
                builder.findingIds.push_back(finding->findingId);
                if (finding->verificationState == "CONTRADICTED") builder.contradicted = true;

                bool const staleFinding = finding->verificationState == "STALE" ||
                                          finding->freshnessUtc.empty();
                for (auto const& citation : finding->sources)
                {
                    std::string const identity = ResearchSourceIdentity(citation);
                    auto const existing = builder.sourceIndex.find(identity);
                    if (existing != builder.sourceIndex.end())
                    {
                        ResearchViewerSource& source = builder.sources[existing->second];
                        source.attributedClis.push_back(finding->producingCli);
                        ++source.citationCount;
                        source.verified = source.verified || citation.verified;
                        source.stale = source.stale || staleFinding || citation.accessedAtUtc.empty();
                        continue;
                    }
                    if (builder.sources.size() >= kMaxResearchViewerSourcesPerClaim)
                    {
                        builder.truncated = true;
                        continue;
                    }
                    ResearchViewerSource source;
                    source.title = BoundedResearchText(citation.title);
                    source.origin = citation.origin;
                    source.pathOrUrl = BoundedResearchText(citation.pathOrUrl, 1000);
                    source.startLine = citation.startLine;
                    source.endLine = citation.endLine;
                    source.sha256 = citation.sha256;
                    source.verified = citation.verified;
                    source.accessedAtUtc = citation.accessedAtUtc;
                    source.stale = staleFinding || citation.accessedAtUtc.empty();
                    source.attributedClis.push_back(finding->producingCli);
                    source.citationCount = 1;
                    source.identity = identity;
                    builder.sourceIndex.emplace(identity, builder.sources.size());
                    builder.sources.push_back(std::move(source));
                }
            }

            for (auto& [normalized, builder] : builders)
            {
                (void)normalized;
                ResearchViewerClaim claim;
                claim.claimEn = BoundedResearchText(builder.claimEn);
                claim.producingClis = builder.producingClis;
                SortUnique(claim.producingClis);
                claim.findingIds = builder.findingIds;
                SortUnique(claim.findingIds);
                claim.sources = builder.sources;
                for (auto& source : claim.sources)
                {
                    SortUnique(source.attributedClis);
                    source.repeatedAcrossClis = source.attributedClis.size() > 1;
                }
                std::sort(claim.sources.begin(), claim.sources.end(),
                          [](ResearchViewerSource const& a, ResearchViewerSource const& b)
                          { return a.identity < b.identity; });
                claim.independentSourceCount = static_cast<int>(claim.sources.size());
                claim.supported = !claim.sources.empty();
                claim.contradicted = builder.contradicted;
                for (auto const& source : claim.sources)
                    claim.anyVerifiedSource = claim.anyVerifiedSource || source.verified;

                if (claim.producingClis.size() > 1 && claim.independentSourceCount <= 1)
                    claim.independenceNoteEn =
                        std::to_string(claim.producingClis.size()) +
                        " CLIs asserted this claim, but their citations resolve to " +
                        std::to_string(claim.independentSourceCount) +
                        " independent source(s). Agreement is not independent evidence.";
                else if (claim.independentSourceCount < claim.producingClis.size())
                    claim.independenceNoteEn =
                        std::to_string(claim.producingClis.size()) + " CLIs asserted this claim from " +
                        std::to_string(claim.independentSourceCount) + " independent source(s).";
                else if (claim.producingClis.size() > 1)
                    claim.independenceNoteEn =
                        std::to_string(claim.producingClis.size()) +
                        " CLIs asserted this claim, each citing a distinct source.";
                else if (claim.supported)
                    claim.independenceNoteEn = "One CLI asserted this claim from " +
                        std::to_string(claim.independentSourceCount) + " source(s).";
                else
                    claim.independenceNoteEn = "This claim cites no source.";

                group.truncated = group.truncated || builder.truncated;
                group.claims.push_back(std::move(claim));
            }

            std::sort(group.claims.begin(), group.claims.end(),
                      [](ResearchViewerClaim const& a, ResearchViewerClaim const& b)
                      { return a.claimEn < b.claimEn; });
            if (group.claims.size() > kMaxResearchViewerClaimsPerGroup)
            {
                group.claims.resize(kMaxResearchViewerClaimsPerGroup);
                group.truncated = true;
            }

            // Contradictions are preserved side by side. A link whose target is
            // absent stays unresolved; it is never dropped or resolved from one
            // side alone.
            for (auto const* finding : sessionFindings)
            {
                if (finding->contradictionFindingId.empty()) continue;
                std::string left = finding->findingId;
                std::string right = finding->contradictionFindingId;
                if (left > right) std::swap(left, right);
                if (!seenContradictions.insert({ left, right }).second) continue;

                ResearchViewerContradiction contradiction;
                contradiction.leftFindingId = left;
                contradiction.rightFindingId = right;
                contradiction.leftProducingClis = producersOf(left);
                contradiction.rightProducingClis = producersOf(right);
                auto const leftClaim = claimByFinding.find(left);
                if (leftClaim != claimByFinding.end())
                    contradiction.leftClaimEn = BoundedResearchText(leftClaim->second);
                auto const rightClaim = claimByFinding.find(right);
                if (rightClaim != claimByFinding.end())
                {
                    contradiction.rightClaimEn = BoundedResearchText(rightClaim->second);
                    contradiction.resolved = true;
                    contradiction.noteEn =
                        "Both contradicting findings are recorded; both are preserved side by side.";
                }
                else
                {
                    contradiction.noteEn =
                        "The linked contradicting finding is not present; this contradiction is "
                        "unresolved and neither side is discarded.";
                }
                group.contradictions.push_back(std::move(contradiction));
            }
            std::sort(group.contradictions.begin(), group.contradictions.end(),
                      [](ResearchViewerContradiction const& a, ResearchViewerContradiction const& b)
                      {
                          return std::tie(a.leftFindingId, a.rightFindingId) <
                                 std::tie(b.leftFindingId, b.rightFindingId);
                      });
            if (group.contradictions.size() > kMaxResearchViewerListEntries)
            {
                group.contradictions.resize(kMaxResearchViewerListEntries);
                group.truncated = true;
            }

            std::size_t repeatedClaims = 0;
            for (auto const& claim : group.claims)
            {
                if (!claim.supported)
                    group.unsupportedClaims.push_back(claim.claimEn);
                bool repeated = false;
                for (auto const& source : claim.sources)
                {
                    if (!source.verified)
                        group.unverifiedSources.push_back(
                            source.title.empty() ? source.identity : source.title);
                    if (source.stale)
                        group.staleSources.push_back(
                            source.title.empty() ? source.identity : source.title);
                    repeated = repeated || source.repeatedAcrossClis;
                }
                if (repeated) ++repeatedClaims;
            }
            auto capList = [](std::vector<std::string>& values)
            {
                std::sort(values.begin(), values.end());
                values.erase(std::unique(values.begin(), values.end()), values.end());
                if (values.size() > kMaxResearchViewerListEntries)
                    values.resize(kMaxResearchViewerListEntries);
            };
            capList(group.unsupportedClaims);
            capList(group.unverifiedSources);
            capList(group.staleSources);

            std::size_t unresolvedContradictions = 0;
            for (auto const& contradiction : group.contradictions)
                if (!contradiction.resolved) ++unresolvedContradictions;

            std::vector<std::string> parts;
            if (!group.missingParticipants.empty())
                parts.push_back(std::to_string(group.missingParticipants.size()) +
                                " required participant(s) did not participate: " +
                                JoinBounded(group.missingParticipants) + ".");
            if (!group.silentParticipants.empty())
                parts.push_back(std::to_string(group.silentParticipants.size()) +
                                " participating CLI(s) recorded no finding: " +
                                JoinBounded(group.silentParticipants) + ".");
            if (sessionFindings.empty())
                parts.push_back("No finding is recorded for this question.");
            if (!group.unsupportedClaims.empty())
                parts.push_back(std::to_string(group.unsupportedClaims.size()) +
                                " claim(s) cite no source.");
            if (!group.unverifiedSources.empty())
                parts.push_back(std::to_string(group.unverifiedSources.size()) +
                                " source(s) are not verified.");
            if (!group.staleSources.empty())
                parts.push_back(std::to_string(group.staleSources.size()) +
                                " source(s) are stale or have no recorded access time.");
            if (!group.contradictions.empty())
                parts.push_back(std::to_string(group.contradictions.size()) +
                                " recorded contradiction(s), " +
                                std::to_string(unresolvedContradictions) + " unresolved.");
            if (repeatedClaims > 0)
                parts.push_back(std::to_string(repeatedClaims) +
                                " claim(s) rest on one source repeated by more than one CLI; "
                                "repetition is not independent evidence.");

            if (parts.empty())
            {
                group.uncertaintyEn =
                    "No recorded uncertainty remains for this question. This states the records "
                    "only; it does not certify the claims as correct.";
            }
            else
            {
                std::string joined;
                for (std::size_t i = 0; i < parts.size(); ++i)
                {
                    if (i) joined.push_back(' ');
                    joined += parts[i];
                }
                group.uncertaintyEn = BoundedResearchText(joined, kMaxResearchViewerUncertaintyBytes);
            }

            if (!group.missingParticipants.empty())
                setBlocker("A required CLI did not participate.");
            if (!group.unsupportedClaims.empty())
                setBlocker("At least one claim cites no source.");
            if (!group.unverifiedSources.empty())
                setBlocker("At least one cited source is not verified.");
            if (unresolvedContradictions > 0)
                setBlocker("At least one contradiction is unresolved.");
            if (group.sessionState != "COMPLETE")
                setBlocker("The research session is not complete (state: " +
                           BoundedResearchText(group.sessionState, 64) + ").");

            result.groups.push_back(std::move(group));
        }

        std::size_t missingTotal = 0;
        bool allComplete = !result.groups.empty();
        for (auto const& group : result.groups)
        {
            missingTotal += group.missingParticipants.size();
            if (group.truncated || !group.missingParticipants.empty() || !group.unsupportedClaims.empty() ||
                !group.unverifiedSources.empty() || group.sessionState != "COMPLETE")
                allComplete = false;
            for (auto const& contradiction : group.contradictions)
                if (!contradiction.resolved) allComplete = false;
        }
        result.complete = allComplete && !result.truncated;

        // Structured totals over the projected groups. Set-based, so an
        // identity reached through several claims is counted once; the
        // verified/shared sets take any occurrence of that property for the
        // identity, matching the per-claim merge that ORs the same flags.
        std::set<std::string> findingIds;
        std::set<std::string> sourceIdentities;
        std::set<std::string> sharedIdentities;
        std::set<std::string> verifiedIdentities;
        int contradictionTotal = 0;
        int silentTotal = 0;
        for (auto const& group : result.groups)
        {
            silentTotal += static_cast<int>(group.silentParticipants.size());
            contradictionTotal += static_cast<int>(group.contradictions.size());
            for (auto const& claim : group.claims)
            {
                findingIds.insert(claim.findingIds.begin(), claim.findingIds.end());
                for (auto const& source : claim.sources)
                {
                    sourceIdentities.insert(source.identity);
                    if (source.repeatedAcrossClis) sharedIdentities.insert(source.identity);
                    if (source.verified) verifiedIdentities.insert(source.identity);
                }
            }
        }
        result.totals.findings = static_cast<int>(findingIds.size());
        result.totals.sources = static_cast<int>(sourceIdentities.size());
        result.totals.sharedSources = static_cast<int>(sharedIdentities.size());
        result.totals.contradictions = contradictionTotal;
        result.totals.silentClis = silentTotal;
        result.totals.verifiedSources = static_cast<int>(verifiedIdentities.size());

        result.summaryEn =
            std::to_string(result.groups.size()) + " question group(s), " +
            std::to_string(findings.size()) + " research finding(s), " +
            std::to_string(missingTotal) + " missing participant(s), " +
            std::to_string(orphanedFindingTotal) +
            " finding(s) not shown because their session is absent.";
        if (result.truncated) result.summaryEn += " Output was truncated at the bounded maximum.";
        return result;
    }
}
