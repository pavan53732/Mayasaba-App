#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS 1
#endif
#include "CouncilEngine.h"
#include "Storage.h"

#ifdef _WIN32
#include <windows.h>
#if defined(__has_include)
#if __has_include(<winsqlite3.h>)
#include <winsqlite3.h>
#define MAYASABA_HAVE_SYSTEM_WINSQLITE3 1
#endif
#endif
#ifndef MAYASABA_HAVE_SYSTEM_WINSQLITE3
#include "winsqlite3_compat.h"
#endif
#else
#include <sqlite3.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <sstream>
#include <unordered_set>

namespace mayasaba::council
{
    using decisions::ComputeJcsSha256;
    using decisions::JsonQuote;
    using decisions::UtcTimestampNow;

    namespace
    {
        gateway::Cli CliAtIndex(std::size_t idx) noexcept
        {
            switch (idx % 3)
            {
            case 0: return gateway::Cli::Hermes;
            case 1: return gateway::Cli::KiloCode;
            default: return gateway::Cli::ClaudeCode;
            }
        }

        std::size_t CliIndex(gateway::Cli cli) noexcept
        {
            return static_cast<std::size_t>(cli);
        }

        std::string ToLowerAscii(std::string_view sv)
        {
            std::string out;
            out.reserve(sv.size());
            for (unsigned char ch : sv)
            {
                out.push_back(static_cast<char>(std::tolower(ch)));
            }
            return out;
        }

        std::string SerializeStringArray(std::vector<std::string> const& v)
        {
            std::string out = "[";
            for (std::size_t i = 0; i < v.size(); ++i)
            {
                if (i > 0) out += ",";
                out += JsonQuote(v[i]);
            }
            out += "]";
            return out;
        }

        std::string SortedUniqueJsonArray(std::vector<std::string> v)
        {
            std::sort(v.begin(), v.end());
            v.erase(std::unique(v.begin(), v.end()), v.end());
            return SerializeStringArray(v);
        }

        // Minimal self-contained JSON value/object/array reader for persisting and
        // reloading CouncilRoundRecord & DecisionPointRecord cleanly in SQLite.
        struct JsonCursor
        {
            std::string_view s;
            std::size_t i{ 0 };

            void SkipWs()
            {
                while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n'))
                    ++i;
            }

            bool Consume(char c)
            {
                SkipWs();
                if (i < s.size() && s[i] == c) { ++i; return true; }
                return false;
            }

            std::string ReadString()
            {
                SkipWs();
                if (i >= s.size() || s[i] != '"') return {};
                ++i;
                std::string out;
                while (i < s.size() && s[i] != '"')
                {
                    if (s[i] == '\\' && i + 1 < s.size())
                    {
                        ++i;
                        switch (s[i])
                        {
                        case '"': out.push_back('"'); break;
                        case '\\': out.push_back('\\'); break;
                        case '/': out.push_back('/'); break;
                        case 'b': out.push_back('\b'); break;
                        case 'f': out.push_back('\f'); break;
                        case 'n': out.push_back('\n'); break;
                        case 'r': out.push_back('\r'); break;
                        case 't': out.push_back('\t'); break;
                        case 'u':
                            if (i + 4 < s.size())
                            {
                                unsigned int cp = 0;
#ifdef _MSC_VER
                                sscanf_s(std::string(s.substr(i + 1, 4)).c_str(), "%4x", &cp);
#else
                                std::sscanf(std::string(s.substr(i + 1, 4)).c_str(), "%4x", &cp);
#endif
                                if (cp < 0x80) out.push_back(static_cast<char>(cp));
                                i += 4;
                            }
                            break;
                        default: out.push_back(s[i]); break;
                        }
                    }
                    else
                    {
                        out.push_back(s[i]);
                    }
                    ++i;
                }
                if (i < s.size() && s[i] == '"') ++i;
                return out;
            }

            std::uint64_t ReadU64()
            {
                SkipWs();
                std::uint64_t v = 0;
                while (i < s.size() && s[i] >= '0' && s[i] <= '9')
                {
                    v = v * 10 + static_cast<std::uint64_t>(s[i] - '0');
                    ++i;
                }
                return v;
            }

            bool ReadBool()
            {
                SkipWs();
                if (s.substr(i, 4) == "true") { i += 4; return true; }
                if (s.substr(i, 5) == "false") { i += 5; return false; }
                return false;
            }

            bool IsNull()
            {
                SkipWs();
                if (s.substr(i, 4) == "null") { i += 4; return true; }
                return false;
            }

            std::vector<std::string> ReadStringArray()
            {
                std::vector<std::string> out;
                if (!Consume('[')) return out;
                while (i < s.size())
                {
                    SkipWs();
                    if (i < s.size() && s[i] == ']') { ++i; break; }
                    out.push_back(ReadString());
                    SkipWs();
                    if (i < s.size() && s[i] == ',') ++i;
                }
                return out;
            }

            void SkipValue()
            {
                SkipWs();
                if (i >= s.size()) return;
                char const c = s[i];
                if (c == '"') { ReadString(); return; }
                if (c == '{')
                {
                    ++i;
                    while (i < s.size())
                    {
                        SkipWs();
                        if (i < s.size() && s[i] == '}') { ++i; break; }
                        ReadString();
                        Consume(':');
                        SkipValue();
                        SkipWs();
                        if (i < s.size() && s[i] == ',') ++i;
                    }
                    return;
                }
                if (c == '[')
                {
                    ++i;
                    while (i < s.size())
                    {
                        SkipWs();
                        if (i < s.size() && s[i] == ']') { ++i; break; }
                        SkipValue();
                        SkipWs();
                        if (i < s.size() && s[i] == ',') ++i;
                    }
                    return;
                }
                while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ']') ++i;
            }
        };

        std::string SerializeClaims(std::vector<ClaimQualityRecord> const& claims)
        {
            std::ostringstream os;
            os << "[";
            for (std::size_t i = 0; i < claims.size(); ++i)
            {
                auto const& c = claims[i];
                if (i > 0) os << ",";
                os << "{"
                   << "\"claimId\":" << JsonQuote(c.claimId) << ","
                   << "\"positionId\":" << JsonQuote(c.positionId) << ","
                   << "\"contextDigest\":" << JsonQuote(c.contextDigest) << ","
                   << "\"classification\":" << static_cast<int>(c.classification) << ","
                   << "\"loadBearing\":" << (c.loadBearing ? "true" : "false") << ","
                   << "\"evidenceState\":" << static_cast<int>(c.evidenceState) << ","
                   << "\"computedGrade\":" << static_cast<int>(c.computedGrade) << ","
                   << "\"sourceIds\":" << SerializeStringArray(c.sourceIds) << ","
                   << "\"premiseClaimIds\":" << SerializeStringArray(c.premiseClaimIds) << ","
                   << "\"contradictingEvidenceIds\":" << SerializeStringArray(c.contradictingEvidenceIds) << ","
                   << "\"authorityId\":" << JsonQuote(c.authorityId) << ","
                   << "\"inferenceRule\":" << JsonQuote(c.inferenceRule) << ","
                   << "\"adequacyNote\":" << JsonQuote(c.adequacyNote) << ","
                   << "\"statementEn\":" << JsonQuote(c.statementEn)
                   << "}";
            }
            os << "]";
            return os.str();
        }

        std::vector<ClaimQualityRecord> ParseClaims(JsonCursor& cur)
        {
            std::vector<ClaimQualityRecord> out;
            if (!cur.Consume('[')) return out;
            while (cur.i < cur.s.size())
            {
                cur.SkipWs();
                if (cur.i < cur.s.size() && cur.s[cur.i] == ']') { ++cur.i; break; }
                if (!cur.Consume('{')) break;
                ClaimQualityRecord c;
                while (cur.i < cur.s.size())
                {
                    cur.SkipWs();
                    if (cur.i < cur.s.size() && cur.s[cur.i] == '}') { ++cur.i; break; }
                    std::string k = cur.ReadString();
                    cur.Consume(':');
                    if (k == "claimId") c.claimId = cur.ReadString();
                    else if (k == "positionId") c.positionId = cur.ReadString();
                    else if (k == "contextDigest") c.contextDigest = cur.ReadString();
                    else if (k == "classification") c.classification = static_cast<ClaimClassification>(cur.ReadU64());
                    else if (k == "loadBearing") c.loadBearing = cur.ReadBool();
                    else if (k == "evidenceState") c.evidenceState = static_cast<EvidenceState>(cur.ReadU64());
                    else if (k == "computedGrade") c.computedGrade = static_cast<ComputedEvidenceGrade>(cur.ReadU64());
                    else if (k == "sourceIds") c.sourceIds = cur.ReadStringArray();
                    else if (k == "premiseClaimIds") c.premiseClaimIds = cur.ReadStringArray();
                    else if (k == "contradictingEvidenceIds") c.contradictingEvidenceIds = cur.ReadStringArray();
                    else if (k == "authorityId") c.authorityId = cur.ReadString();
                    else if (k == "inferenceRule") c.inferenceRule = cur.ReadString();
                    else if (k == "adequacyNote") c.adequacyNote = cur.ReadString();
                    else if (k == "statementEn") c.statementEn = cur.ReadString();
                    else cur.SkipValue();
                    cur.SkipWs();
                    if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                }
                out.push_back(std::move(c));
                cur.SkipWs();
                if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
            }
            return out;
        }

        std::string SerializeRound(CouncilRoundRecord const& r)
        {
            std::ostringstream os;
            os << "{"
               << "\"roundId\":" << JsonQuote(r.roundId) << ","
               << "\"decisionPointId\":" << JsonQuote(r.decisionPointId) << ","
               << "\"projectId\":" << JsonQuote(r.projectId) << ","
               << "\"projectPointOrdinal\":" << r.projectPointOrdinal << ","
               << "\"roundNumber\":" << r.roundNumber << ","
               << "\"approvedEpoch\":" << r.approvedEpoch << ","
               << "\"contextDigest\":" << JsonQuote(r.contextDigest) << ","
               << "\"baselineContextDigest\":" << JsonQuote(r.baselineContextDigest) << ","
               << "\"chair\":" << static_cast<int>(r.roles.chairProposer) << ","
               << "\"skeptic\":" << static_cast<int>(r.roles.skeptic) << ","
               << "\"verifier\":" << static_cast<int>(r.roles.verifier) << ","
               << "\"assignmentDigest\":" << JsonQuote(r.roles.assignmentDigest) << ","
               << "\"phase\":" << static_cast<int>(r.phase) << ","
               << "\"proposalsDisclosed\":" << (r.proposalsDisclosed ? "true" : "false") << ","
               << "\"frozenProposalDigest\":" << JsonQuote(r.frozenProposalDigest) << ","
               << "\"comparablePositionDigest\":" << JsonQuote(r.comparablePositionDigest) << ","
               << "\"externalOutcome\":" << static_cast<int>(r.externalOutcome) << ","
               << "\"continueCause\":" << static_cast<int>(r.continueCause) << ","
               << "\"blockedReasonEn\":" << JsonQuote(r.blockedReasonEn) << ","
               << "\"createdAtUtc\":" << JsonQuote(r.createdAtUtc) << ","
               << "\"updatedAtUtc\":" << JsonQuote(r.updatedAtUtc) << ",";

            os << "\"proposals\":[";
            for (std::size_t i = 0; i < r.proposals.size(); ++i)
            {
                auto const& p = r.proposals[i];
                if (i > 0) os << ",";
                os << "{"
                   << "\"positionId\":" << JsonQuote(p.positionId) << ","
                   << "\"cli\":" << static_cast<int>(p.cli) << ","
                   << "\"sessionId\":" << JsonQuote(p.sessionId) << ","
                   << "\"approvedEpoch\":" << p.approvedEpoch << ","
                   << "\"contextDigest\":" << JsonQuote(p.contextDigest) << ","
                   << "\"predecessorPositionId\":" << JsonQuote(p.predecessorPositionId) << ","
                   << "\"proposedOptionId\":" << JsonQuote(p.proposedOptionId) << ","
                   << "\"optionTitleEn\":" << JsonQuote(p.optionTitleEn) << ","
                   << "\"rationaleEn\":" << JsonQuote(p.rationaleEn) << ","
                   << "\"expectedCostEn\":" << JsonQuote(p.expectedCostEn) << ","
                   << "\"risksEn\":" << JsonQuote(p.risksEn) << ","
                   << "\"reversibilityEn\":" << JsonQuote(p.reversibilityEn) << ","
                   << "\"affectedRequirementIds\":" << SerializeStringArray(p.affectedRequirementIds) << ","
                   << "\"claims\":" << SerializeClaims(p.claims) << ","
                   << "\"positionDigest\":" << JsonQuote(p.positionDigest) << ","
                   << "\"frozenAtUtc\":" << JsonQuote(p.frozenAtUtc)
                   << "}";
            }
            os << "],";

            os << "\"critiqueAssignments\":[";
            for (std::size_t i = 0; i < r.critiqueAssignments.size(); ++i)
            {
                auto const& a = r.critiqueAssignments[i];
                if (i > 0) os << ",";
                os << "{"
                   << "\"assignmentId\":" << JsonQuote(a.assignmentId) << ","
                   << "\"slot\":" << static_cast<int>(a.slot) << ","
                   << "\"reviewerCli\":" << static_cast<int>(a.reviewerCli) << ","
                   << "\"targetCli\":" << static_cast<int>(a.targetCli) << ","
                   << "\"targetPositionId\":" << JsonQuote(a.targetPositionId) << ","
                   << "\"completed\":" << (a.completed ? "true" : "false") << ","
                   << "\"critiqueId\":" << JsonQuote(a.critiqueId)
                   << "}";
            }
            os << "],";

            os << "\"critiques\":[";
            for (std::size_t i = 0; i < r.critiques.size(); ++i)
            {
                auto const& c = r.critiques[i];
                if (i > 0) os << ",";
                os << "{"
                   << "\"critiqueId\":" << JsonQuote(c.critiqueId) << ","
                   << "\"assignmentId\":" << JsonQuote(c.assignmentId) << ","
                   << "\"slot\":" << static_cast<int>(c.slot) << ","
                   << "\"reviewerCli\":" << static_cast<int>(c.reviewerCli) << ","
                   << "\"targetCli\":" << static_cast<int>(c.targetCli) << ","
                   << "\"targetPositionId\":" << JsonQuote(c.targetPositionId) << ","
                   << "\"targetClaimIds\":" << SerializeStringArray(c.targetClaimIds) << ","
                   << "\"contextDigest\":" << JsonQuote(c.contextDigest) << ","
                   << "\"blocksPositiveResult\":" << (c.blocksPositiveResult ? "true" : "false") << ","
                   << "\"summaryEn\":" << JsonQuote(c.summaryEn) << ","
                   << "\"failureConditionEn\":" << JsonQuote(c.failureConditionEn) << ","
                   << "\"falsifiableCheckEn\":" << JsonQuote(c.falsifiableCheckEn) << ","
                   << "\"evidenceIds\":" << SerializeStringArray(c.evidenceIds) << ","
                   << "\"critiqueDigest\":" << JsonQuote(c.critiqueDigest) << ","
                   << "\"createdAtUtc\":" << JsonQuote(c.createdAtUtc)
                   << "}";
            }
            os << "],";

            os << "\"rebuttals\":[";
            for (std::size_t i = 0; i < r.rebuttals.size(); ++i)
            {
                auto const& b = r.rebuttals[i];
                if (i > 0) os << ",";
                os << "{"
                   << "\"rebuttalId\":" << JsonQuote(b.rebuttalId) << ","
                   << "\"authorCli\":" << static_cast<int>(b.authorCli) << ","
                   << "\"targetCritiqueId\":" << JsonQuote(b.targetCritiqueId) << ","
                   << "\"targetPositionId\":" << JsonQuote(b.targetPositionId) << ","
                   << "\"rebuttalEn\":" << JsonQuote(b.rebuttalEn) << ","
                   << "\"successorRevisionId\":" << JsonQuote(b.successorRevisionId) << ","
                   << "\"createdAtUtc\":" << JsonQuote(b.createdAtUtc)
                   << "}";
            }
            os << "],";

            os << "\"revisions\":[";
            for (std::size_t i = 0; i < r.revisions.size(); ++i)
            {
                auto const& rev = r.revisions[i];
                if (i > 0) os << ",";
                os << "{"
                   << "\"revisionId\":" << JsonQuote(rev.revisionId) << ","
                   << "\"authorCli\":" << static_cast<int>(rev.authorCli) << ","
                   << "\"predecessorPositionId\":" << JsonQuote(rev.predecessorPositionId) << ","
                   << "\"rebuttalId\":" << JsonQuote(rev.rebuttalId) << ","
                   << "\"rationaleEn\":" << JsonQuote(rev.rationaleEn) << ","
                   << "\"claims\":" << SerializeClaims(rev.claims) << ","
                   << "\"revisionDigest\":" << JsonQuote(rev.revisionDigest) << ","
                   << "\"createdAtUtc\":" << JsonQuote(rev.createdAtUtc)
                   << "}";
            }
            os << "],";

            os << "\"synthesis\":";
            if (!r.synthesis.has_value())
            {
                os << "null,";
            }
            else
            {
                auto const& s = *r.synthesis;
                os << "{"
                   << "\"synthesisId\":" << JsonQuote(s.synthesisId) << ","
                   << "\"chairCli\":" << static_cast<int>(s.chairCli) << ","
                   << "\"approvedEpoch\":" << s.approvedEpoch << ","
                   << "\"contextDigest\":" << JsonQuote(s.contextDigest) << ","
                   << "\"survivingPositionIds\":" << SerializeStringArray(s.survivingPositionIds) << ","
                   << "\"summaryEn\":" << JsonQuote(s.summaryEn) << ","
                   << "\"rationaleEn\":" << JsonQuote(s.rationaleEn) << ","
                   << "\"proposedResolutionEn\":" << JsonQuote(s.proposedResolutionEn) << ","
                   << "\"sharedAssumptionChallengeIds\":" << SerializeStringArray(s.sharedAssumptionChallengeIds) << ","
                   << "\"revisionNumber\":" << s.revisionNumber << ","
                   << "\"synthesisDigest\":" << JsonQuote(s.synthesisDigest) << ","
                   << "\"coverageDigest\":" << JsonQuote(s.coverageDigest) << ","
                   << "\"alternativeMatrixDigest\":" << JsonQuote(s.alternativeMatrixDigest) << ","
                   << "\"createdAtUtc\":" << JsonQuote(s.createdAtUtc) << ","
                   << "\"coverageMatrix\":[";
                for (std::size_t i = 0; i < s.coverageMatrix.size(); ++i)
                {
                    auto const& m = s.coverageMatrix[i];
                    if (i > 0) os << ",";
                    os << "{"
                       << "\"slot\":" << static_cast<int>(m.slot) << ","
                       << "\"critiqueId\":" << JsonQuote(m.critiqueId) << ","
                       << "\"targetPositionId\":" << JsonQuote(m.targetPositionId) << ","
                       << "\"targetClaimIds\":" << SerializeStringArray(m.targetClaimIds) << ","
                       << "\"contextDigest\":" << JsonQuote(m.contextDigest) << ","
                       << "\"disposition\":" << static_cast<int>(m.disposition) << ","
                       << "\"evidenceIds\":" << SerializeStringArray(m.evidenceIds) << ","
                       << "\"tradeoffIds\":" << SerializeStringArray(m.tradeoffIds) << ","
                       << "\"checksSummaryEn\":" << JsonQuote(m.checksSummaryEn) << ","
                       << "\"successorRevisionId\":" << JsonQuote(m.successorRevisionId) << ","
                       << "\"factualQuestionId\":" << JsonQuote(m.factualQuestionId)
                       << "}";
                }
                os << "]},";
            }

            os << "\"synthesisReviews\":[";
            for (std::size_t i = 0; i < r.synthesisReviews.size(); ++i)
            {
                auto const& rv = r.synthesisReviews[i];
                if (i > 0) os << ",";
                os << "{"
                   << "\"reviewId\":" << JsonQuote(rv.reviewId) << ","
                   << "\"reviewerCli\":" << static_cast<int>(rv.reviewerCli) << ","
                   << "\"synthesisId\":" << JsonQuote(rv.synthesisId) << ","
                   << "\"synthesisDigest\":" << JsonQuote(rv.synthesisDigest) << ","
                   << "\"coverageDigest\":" << JsonQuote(rv.coverageDigest) << ","
                   << "\"disposition\":" << static_cast<int>(rv.disposition) << ","
                   << "\"notesEn\":" << JsonQuote(rv.notesEn) << ","
                   << "\"createdAtUtc\":" << JsonQuote(rv.createdAtUtc)
                   << "}";
            }
            os << "]}";
            return os.str();
        }

        CouncilRoundRecord DeserializeRound(std::string_view json)
        {
            CouncilRoundRecord r;
            JsonCursor cur{ json, 0 };
            if (!cur.Consume('{')) return r;
            while (cur.i < cur.s.size())
            {
                cur.SkipWs();
                if (cur.i < cur.s.size() && cur.s[cur.i] == '}') { ++cur.i; break; }
                std::string k = cur.ReadString();
                cur.Consume(':');
                if (k == "roundId") r.roundId = cur.ReadString();
                else if (k == "decisionPointId") r.decisionPointId = cur.ReadString();
                else if (k == "projectId") r.projectId = cur.ReadString();
                else if (k == "projectPointOrdinal") r.projectPointOrdinal = cur.ReadU64();
                else if (k == "roundNumber") r.roundNumber = static_cast<std::uint32_t>(cur.ReadU64());
                else if (k == "approvedEpoch") r.approvedEpoch = cur.ReadU64();
                else if (k == "contextDigest") r.contextDigest = cur.ReadString();
                else if (k == "baselineContextDigest") r.baselineContextDigest = cur.ReadString();
                else if (k == "chair") r.roles.chairProposer = CliAtIndex(static_cast<std::size_t>(cur.ReadU64()));
                else if (k == "skeptic") r.roles.skeptic = CliAtIndex(static_cast<std::size_t>(cur.ReadU64()));
                else if (k == "verifier") r.roles.verifier = CliAtIndex(static_cast<std::size_t>(cur.ReadU64()));
                else if (k == "assignmentDigest") r.roles.assignmentDigest = cur.ReadString();
                else if (k == "phase") r.phase = static_cast<CouncilRoundPhase>(cur.ReadU64());
                else if (k == "proposalsDisclosed") r.proposalsDisclosed = cur.ReadBool();
                else if (k == "frozenProposalDigest") r.frozenProposalDigest = cur.ReadString();
                else if (k == "comparablePositionDigest") r.comparablePositionDigest = cur.ReadString();
                else if (k == "externalOutcome") r.externalOutcome = static_cast<ExternalRoundOutcome>(cur.ReadU64());
                else if (k == "continueCause") r.continueCause = static_cast<ContinueCause>(cur.ReadU64());
                else if (k == "blockedReasonEn") r.blockedReasonEn = cur.ReadString();
                else if (k == "createdAtUtc") r.createdAtUtc = cur.ReadString();
                else if (k == "updatedAtUtc") r.updatedAtUtc = cur.ReadString();
                else if (k == "proposals")
                {
                    if (cur.Consume('['))
                    {
                        while (cur.i < cur.s.size())
                        {
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ']') { ++cur.i; break; }
                            if (!cur.Consume('{')) break;
                            FrozenPosition p;
                            p.decisionPointId = r.decisionPointId;
                            p.roundId = r.roundId;
                            while (cur.i < cur.s.size())
                            {
                                cur.SkipWs();
                                if (cur.i < cur.s.size() && cur.s[cur.i] == '}') { ++cur.i; break; }
                                std::string pk = cur.ReadString();
                                cur.Consume(':');
                                if (pk == "positionId") p.positionId = cur.ReadString();
                                else if (pk == "cli") p.cli = CliAtIndex(static_cast<std::size_t>(cur.ReadU64()));
                                else if (pk == "sessionId") p.sessionId = cur.ReadString();
                                else if (pk == "approvedEpoch") p.approvedEpoch = cur.ReadU64();
                                else if (pk == "contextDigest") p.contextDigest = cur.ReadString();
                                else if (pk == "predecessorPositionId") p.predecessorPositionId = cur.ReadString();
                                else if (pk == "proposedOptionId") p.proposedOptionId = cur.ReadString();
                                else if (pk == "optionTitleEn") p.optionTitleEn = cur.ReadString();
                                else if (pk == "rationaleEn") p.rationaleEn = cur.ReadString();
                                else if (pk == "expectedCostEn") p.expectedCostEn = cur.ReadString();
                                else if (pk == "risksEn") p.risksEn = cur.ReadString();
                                else if (pk == "reversibilityEn") p.reversibilityEn = cur.ReadString();
                                else if (pk == "affectedRequirementIds") p.affectedRequirementIds = cur.ReadStringArray();
                                else if (pk == "claims") p.claims = ParseClaims(cur);
                                else if (pk == "positionDigest") p.positionDigest = cur.ReadString();
                                else if (pk == "frozenAtUtc") p.frozenAtUtc = cur.ReadString();
                                else cur.SkipValue();
                                cur.SkipWs();
                                if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                            }
                            r.proposals.push_back(std::move(p));
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                        }
                    }
                }
                else if (k == "critiqueAssignments")
                {
                    if (cur.Consume('['))
                    {
                        while (cur.i < cur.s.size())
                        {
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ']') { ++cur.i; break; }
                            if (!cur.Consume('{')) break;
                            DirectedCritiqueAssignment a;
                            while (cur.i < cur.s.size())
                            {
                                cur.SkipWs();
                                if (cur.i < cur.s.size() && cur.s[cur.i] == '}') { ++cur.i; break; }
                                std::string ak = cur.ReadString();
                                cur.Consume(':');
                                if (ak == "assignmentId") a.assignmentId = cur.ReadString();
                                else if (ak == "slot") a.slot = static_cast<CritiqueSlot>(cur.ReadU64());
                                else if (ak == "reviewerCli") a.reviewerCli = CliAtIndex(static_cast<std::size_t>(cur.ReadU64()));
                                else if (ak == "targetCli") a.targetCli = CliAtIndex(static_cast<std::size_t>(cur.ReadU64()));
                                else if (ak == "targetPositionId") a.targetPositionId = cur.ReadString();
                                else if (ak == "completed") a.completed = cur.ReadBool();
                                else if (ak == "critiqueId") a.critiqueId = cur.ReadString();
                                else cur.SkipValue();
                                cur.SkipWs();
                                if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                            }
                            r.critiqueAssignments.push_back(std::move(a));
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                        }
                    }
                }
                else if (k == "critiques")
                {
                    if (cur.Consume('['))
                    {
                        while (cur.i < cur.s.size())
                        {
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ']') { ++cur.i; break; }
                            if (!cur.Consume('{')) break;
                            CritiqueRecord c;
                            while (cur.i < cur.s.size())
                            {
                                cur.SkipWs();
                                if (cur.i < cur.s.size() && cur.s[cur.i] == '}') { ++cur.i; break; }
                                std::string ck = cur.ReadString();
                                cur.Consume(':');
                                if (ck == "critiqueId") c.critiqueId = cur.ReadString();
                                else if (ck == "assignmentId") c.assignmentId = cur.ReadString();
                                else if (ck == "slot") c.slot = static_cast<CritiqueSlot>(cur.ReadU64());
                                else if (ck == "reviewerCli") c.reviewerCli = CliAtIndex(static_cast<std::size_t>(cur.ReadU64()));
                                else if (ck == "targetCli") c.targetCli = CliAtIndex(static_cast<std::size_t>(cur.ReadU64()));
                                else if (ck == "targetPositionId") c.targetPositionId = cur.ReadString();
                                else if (ck == "targetClaimIds") c.targetClaimIds = cur.ReadStringArray();
                                else if (ck == "contextDigest") c.contextDigest = cur.ReadString();
                                else if (ck == "blocksPositiveResult") c.blocksPositiveResult = cur.ReadBool();
                                else if (ck == "summaryEn") c.summaryEn = cur.ReadString();
                                else if (ck == "failureConditionEn") c.failureConditionEn = cur.ReadString();
                                else if (ck == "falsifiableCheckEn") c.falsifiableCheckEn = cur.ReadString();
                                else if (ck == "evidenceIds") c.evidenceIds = cur.ReadStringArray();
                                else if (ck == "critiqueDigest") c.critiqueDigest = cur.ReadString();
                                else if (ck == "createdAtUtc") c.createdAtUtc = cur.ReadString();
                                else cur.SkipValue();
                                cur.SkipWs();
                                if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                            }
                            r.critiques.push_back(std::move(c));
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                        }
                    }
                }
                else if (k == "rebuttals")
                {
                    if (cur.Consume('['))
                    {
                        while (cur.i < cur.s.size())
                        {
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ']') { ++cur.i; break; }
                            if (!cur.Consume('{')) break;
                            RebuttalRecord b;
                            b.roundId = r.roundId;
                            while (cur.i < cur.s.size())
                            {
                                cur.SkipWs();
                                if (cur.i < cur.s.size() && cur.s[cur.i] == '}') { ++cur.i; break; }
                                std::string bk = cur.ReadString();
                                cur.Consume(':');
                                if (bk == "rebuttalId") b.rebuttalId = cur.ReadString();
                                else if (bk == "authorCli") b.authorCli = CliAtIndex(static_cast<std::size_t>(cur.ReadU64()));
                                else if (bk == "targetCritiqueId") b.targetCritiqueId = cur.ReadString();
                                else if (bk == "targetPositionId") b.targetPositionId = cur.ReadString();
                                else if (bk == "rebuttalEn") b.rebuttalEn = cur.ReadString();
                                else if (bk == "successorRevisionId") b.successorRevisionId = cur.ReadString();
                                else if (bk == "createdAtUtc") b.createdAtUtc = cur.ReadString();
                                else cur.SkipValue();
                                cur.SkipWs();
                                if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                            }
                            r.rebuttals.push_back(std::move(b));
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                        }
                    }
                }
                else if (k == "revisions")
                {
                    if (cur.Consume('['))
                    {
                        while (cur.i < cur.s.size())
                        {
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ']') { ++cur.i; break; }
                            if (!cur.Consume('{')) break;
                            PositionRevision rev;
                            rev.decisionPointId = r.decisionPointId;
                            rev.roundId = r.roundId;
                            while (cur.i < cur.s.size())
                            {
                                cur.SkipWs();
                                if (cur.i < cur.s.size() && cur.s[cur.i] == '}') { ++cur.i; break; }
                                std::string rk = cur.ReadString();
                                cur.Consume(':');
                                if (rk == "revisionId") rev.revisionId = cur.ReadString();
                                else if (rk == "authorCli") rev.authorCli = CliAtIndex(static_cast<std::size_t>(cur.ReadU64()));
                                else if (rk == "predecessorPositionId") rev.predecessorPositionId = cur.ReadString();
                                else if (rk == "rebuttalId") rev.rebuttalId = cur.ReadString();
                                else if (rk == "rationaleEn") rev.rationaleEn = cur.ReadString();
                                else if (rk == "claims") rev.claims = ParseClaims(cur);
                                else if (rk == "revisionDigest") rev.revisionDigest = cur.ReadString();
                                else if (rk == "createdAtUtc") rev.createdAtUtc = cur.ReadString();
                                else cur.SkipValue();
                                cur.SkipWs();
                                if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                            }
                            r.revisions.push_back(std::move(rev));
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                        }
                    }
                }
                else if (k == "synthesis")
                {
                    if (!cur.IsNull() && cur.Consume('{'))
                    {
                        SynthesisRecord s;
                        s.decisionPointId = r.decisionPointId;
                        s.roundId = r.roundId;
                        while (cur.i < cur.s.size())
                        {
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == '}') { ++cur.i; break; }
                            std::string sk = cur.ReadString();
                            cur.Consume(':');
                            if (sk == "synthesisId") s.synthesisId = cur.ReadString();
                            else if (sk == "chairCli") s.chairCli = CliAtIndex(static_cast<std::size_t>(cur.ReadU64()));
                            else if (sk == "approvedEpoch") s.approvedEpoch = cur.ReadU64();
                            else if (sk == "contextDigest") s.contextDigest = cur.ReadString();
                            else if (sk == "survivingPositionIds") s.survivingPositionIds = cur.ReadStringArray();
                            else if (sk == "summaryEn") s.summaryEn = cur.ReadString();
                            else if (sk == "rationaleEn") s.rationaleEn = cur.ReadString();
                            else if (sk == "proposedResolutionEn") s.proposedResolutionEn = cur.ReadString();
                            else if (sk == "sharedAssumptionChallengeIds") s.sharedAssumptionChallengeIds = cur.ReadStringArray();
                            else if (sk == "revisionNumber") s.revisionNumber = static_cast<std::uint32_t>(cur.ReadU64());
                            else if (sk == "synthesisDigest") s.synthesisDigest = cur.ReadString();
                            else if (sk == "coverageDigest") s.coverageDigest = cur.ReadString();
                            else if (sk == "alternativeMatrixDigest") s.alternativeMatrixDigest = cur.ReadString();
                            else if (sk == "createdAtUtc") s.createdAtUtc = cur.ReadString();
                            else if (sk == "coverageMatrix")
                            {
                                if (cur.Consume('['))
                                {
                                    while (cur.i < cur.s.size())
                                    {
                                        cur.SkipWs();
                                        if (cur.i < cur.s.size() && cur.s[cur.i] == ']') { ++cur.i; break; }
                                        if (!cur.Consume('{')) break;
                                        DirectedCritiqueCoverage m;
                                        while (cur.i < cur.s.size())
                                        {
                                            cur.SkipWs();
                                            if (cur.i < cur.s.size() && cur.s[cur.i] == '}') { ++cur.i; break; }
                                            std::string mk = cur.ReadString();
                                            cur.Consume(':');
                                            if (mk == "slot") m.slot = static_cast<CritiqueSlot>(cur.ReadU64());
                                            else if (mk == "critiqueId") m.critiqueId = cur.ReadString();
                                            else if (mk == "targetPositionId") m.targetPositionId = cur.ReadString();
                                            else if (mk == "targetClaimIds") m.targetClaimIds = cur.ReadStringArray();
                                            else if (mk == "contextDigest") m.contextDigest = cur.ReadString();
                                            else if (mk == "disposition") m.disposition = static_cast<CritiqueDisposition>(cur.ReadU64());
                                            else if (mk == "evidenceIds") m.evidenceIds = cur.ReadStringArray();
                                            else if (mk == "tradeoffIds") m.tradeoffIds = cur.ReadStringArray();
                                            else if (mk == "checksSummaryEn") m.checksSummaryEn = cur.ReadString();
                                            else if (mk == "successorRevisionId") m.successorRevisionId = cur.ReadString();
                                            else if (mk == "factualQuestionId") m.factualQuestionId = cur.ReadString();
                                            else cur.SkipValue();
                                            cur.SkipWs();
                                            if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                                        }
                                        s.coverageMatrix.push_back(std::move(m));
                                        cur.SkipWs();
                                        if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                                    }
                                }
                            }
                            else cur.SkipValue();
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                        }
                        r.synthesis = std::move(s);
                    }
                }
                else if (k == "synthesisReviews")
                {
                    if (cur.Consume('['))
                    {
                        while (cur.i < cur.s.size())
                        {
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ']') { ++cur.i; break; }
                            if (!cur.Consume('{')) break;
                            SynthesisReviewProof rv;
                            while (cur.i < cur.s.size())
                            {
                                cur.SkipWs();
                                if (cur.i < cur.s.size() && cur.s[cur.i] == '}') { ++cur.i; break; }
                                std::string vk = cur.ReadString();
                                cur.Consume(':');
                                if (vk == "reviewId") rv.reviewId = cur.ReadString();
                                else if (vk == "reviewerCli") rv.reviewerCli = CliAtIndex(static_cast<std::size_t>(cur.ReadU64()));
                                else if (vk == "synthesisId") rv.synthesisId = cur.ReadString();
                                else if (vk == "synthesisDigest") rv.synthesisDigest = cur.ReadString();
                                else if (vk == "coverageDigest") rv.coverageDigest = cur.ReadString();
                                else if (vk == "disposition") rv.disposition = static_cast<SynthesisReviewDisposition>(cur.ReadU64());
                                else if (vk == "notesEn") rv.notesEn = cur.ReadString();
                                else if (vk == "createdAtUtc") rv.createdAtUtc = cur.ReadString();
                                else cur.SkipValue();
                                cur.SkipWs();
                                if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                            }
                            r.synthesisReviews.push_back(std::move(rv));
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                        }
                    }
                }
                else cur.SkipValue();
                cur.SkipWs();
                if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
            }
            r.roles.projectPointOrdinal = r.projectPointOrdinal;
            r.roles.roundNumber = r.roundNumber;
            return r;
        }

        struct SqliteStmt
        {
            sqlite3_stmt* stmt{ nullptr };
            ~SqliteStmt() { if (stmt) sqlite3_finalize(stmt); }
            SqliteStmt() = default;
            SqliteStmt(SqliteStmt const&) = delete;
            SqliteStmt& operator=(SqliteStmt const&) = delete;
        };

        bool Prepare(sqlite3* db, char const* sql, SqliteStmt& out, std::string& errorEn)
        {
            if (sqlite3_prepare_v2(db, sql, -1, &out.stmt, nullptr) != SQLITE_OK)
            {
                errorEn = sqlite3_errmsg(db);
                return false;
            }
            return true;
        }

        void BindText(sqlite3_stmt* stmt, int idx, std::string const& s)
        {
            sqlite3_bind_text(stmt, idx, s.c_str(), static_cast<int>(s.size()), SQLITE_TRANSIENT);
        }

        std::string ColText(sqlite3_stmt* stmt, int idx)
        {
            auto const* ptr = reinterpret_cast<char const*>(sqlite3_column_text(stmt, idx));
            int const bytes = sqlite3_column_bytes(stmt, idx);
            if (!ptr || bytes <= 0) return {};
            return std::string(ptr, static_cast<std::size_t>(bytes));
        }
    }

    // ------------------------------------------------------------------
    // Enum Text Helpers
    // ------------------------------------------------------------------

    char const* CouncilRoundPhaseText(CouncilRoundPhase phase) noexcept
    {
        switch (phase)
        {
        case CouncilRoundPhase::Allocated: return "ALLOCATED";
        case CouncilRoundPhase::CollectingProposals: return "COLLECTING_PROPOSALS";
        case CouncilRoundPhase::ProposalsFrozen: return "PROPOSALS_FROZEN";
        case CouncilRoundPhase::CollectingCritiques: return "COLLECTING_CRITIQUES";
        case CouncilRoundPhase::CollectingRebuttals: return "COLLECTING_REBUTTALS";
        case CouncilRoundPhase::Synthesizing: return "SYNTHESIZING";
        case CouncilRoundPhase::AwaitingSynthesisReviews: return "AWAITING_SYNTHESIS_REVIEWS";
        case CouncilRoundPhase::Complete: return "COMPLETE";
        case CouncilRoundPhase::Blocked: return "BLOCKED";
        case CouncilRoundPhase::Paused: return "PAUSED";
        }
        return "BLOCKED";
    }

    char const* TriggerClassText(TriggerClass tc) noexcept
    {
        switch (tc)
        {
        case TriggerClass::LifecycleGate: return "LIFECYCLE_GATE";
        case TriggerClass::ExecutionOrValidationEvent: return "EXECUTION_OR_VALIDATION_EVENT";
        case TriggerClass::UserDecisionReopening: return "USER_DECISION_REOPENING";
        case TriggerClass::MaterialScopeChange: return "MATERIAL_SCOPE_CHANGE";
        case TriggerClass::NonMaterial: return "NON_MATERIAL";
        }
        return "NON_MATERIAL";
    }

    char const* ClaimClassificationText(ClaimClassification c) noexcept
    {
        switch (c)
        {
        case ClaimClassification::EmpiricalObservation: return "EMPIRICAL_OBSERVATION";
        case ClaimClassification::AuthoritativeConstraint: return "AUTHORITATIVE_CONSTRAINT";
        case ClaimClassification::LogicalInference: return "LOGICAL_INFERENCE";
        case ClaimClassification::UserPreference: return "USER_PREFERENCE";
        case ClaimClassification::Assumption: return "ASSUMPTION";
        }
        return "ASSUMPTION";
    }

    char const* CritiqueDispositionText(CritiqueDisposition d) noexcept
    {
        switch (d)
        {
        case CritiqueDisposition::ResolvedByRevision: return "RESOLVED_BY_REVISION";
        case CritiqueDisposition::RefutedByEvidence: return "REFUTED_BY_EVIDENCE";
        case CritiqueDisposition::SurvivingTradeOff: return "SURVIVING_TRADE_OFF";
        case CritiqueDisposition::UnresolvedFact: return "UNRESOLVED_FACT";
        case CritiqueDisposition::UnresolvedChallenge: return "UNRESOLVED_CHALLENGE";
        }
        return "UNRESOLVED_CHALLENGE";
    }

    char const* ContinueCauseText(ContinueCause c) noexcept
    {
        switch (c)
        {
        case ContinueCause::None: return "NONE";
        case ContinueCause::PositionSetChanged: return "POSITION_SET_CHANGED";
        case ContinueCause::MaterialConflictRequiresReview: return "MATERIAL_CONFLICT_REQUIRES_REVIEW";
        case ContinueCause::ConvergenceConfirmationPending: return "CONVERGENCE_CONFIRMATION_PENDING";
        }
        return "NONE";
    }

    char const* ExternalRoundOutcomeText(ExternalRoundOutcome o) noexcept
    {
        switch (o)
        {
        case ExternalRoundOutcome::None: return "NONE";
        case ExternalRoundOutcome::Converged: return "CONVERGED";
        case ExternalRoundOutcome::Synthesized: return "SYNTHESIZED";
        case ExternalRoundOutcome::CapReached: return "CAP_REACHED";
        case ExternalRoundOutcome::Escalated: return "ESCALATED";
        case ExternalRoundOutcome::SealedWithOpenQuestion: return "SEALED_WITH_OPEN_QUESTION";
        }
        return "NONE";
    }

    char const* QualityGateOutcomeText(QualityGateOutcome q) noexcept
    {
        switch (q)
        {
        case QualityGateOutcome::ParticipationIncomplete: return "PARTICIPATION_INCOMPLETE";
        case QualityGateOutcome::QualityRefused: return "QUALITY_REFUSED";
        case QualityGateOutcome::EvidenceBlocked: return "EVIDENCE_BLOCKED";
        case QualityGateOutcome::D03OpenFact: return "D03_OPEN_FACT";
        case QualityGateOutcome::D03Escalated: return "D03_ESCALATED";
        case QualityGateOutcome::D03Continue: return "D03_CONTINUE";
        case QualityGateOutcome::EligibleSynthesis: return "ELIGIBLE_SYNTHESIS";
        case QualityGateOutcome::EligibleConvergence: return "ELIGIBLE_CONVERGENCE";
        case QualityGateOutcome::HoldAuthority: return "HOLD_AUTHORITY";
        case QualityGateOutcome::StaleReviewRefused: return "STALE_REVIEW_REFUSED";
        case QualityGateOutcome::CapReached: return "CAP_REACHED";
        case QualityGateOutcome::Blocked: return "BLOCKED";
        }
        return "BLOCKED";
    }

    char const* CritiqueSlotText(CritiqueSlot s) noexcept
    {
        switch (s)
        {
        case CritiqueSlot::HermesToKilo: return "HERMES>KILO_CODE";
        case CritiqueSlot::HermesToClaude: return "HERMES>CLAUDE_CODE";
        case CritiqueSlot::KiloToHermes: return "KILO_CODE>HERMES";
        case CritiqueSlot::KiloToClaude: return "KILO_CODE>CLAUDE_CODE";
        case CritiqueSlot::ClaudeToHermes: return "CLAUDE_CODE>HERMES";
        case CritiqueSlot::ClaudeToKilo: return "CLAUDE_CODE>KILO_CODE";
        }
        return "HERMES>KILO_CODE";
    }

    std::pair<gateway::Cli, gateway::Cli> CritiqueSlotEndpoints(CritiqueSlot s) noexcept
    {
        switch (s)
        {
        case CritiqueSlot::HermesToKilo: return { gateway::Cli::Hermes, gateway::Cli::KiloCode };
        case CritiqueSlot::HermesToClaude: return { gateway::Cli::Hermes, gateway::Cli::ClaudeCode };
        case CritiqueSlot::KiloToHermes: return { gateway::Cli::KiloCode, gateway::Cli::Hermes };
        case CritiqueSlot::KiloToClaude: return { gateway::Cli::KiloCode, gateway::Cli::ClaudeCode };
        case CritiqueSlot::ClaudeToHermes: return { gateway::Cli::ClaudeCode, gateway::Cli::Hermes };
        case CritiqueSlot::ClaudeToKilo: return { gateway::Cli::ClaudeCode, gateway::Cli::KiloCode };
        }
        return { gateway::Cli::Hermes, gateway::Cli::KiloCode };
    }

    std::optional<CritiqueSlot> FindCritiqueSlot(gateway::Cli reviewer, gateway::Cli target) noexcept
    {
        if (reviewer == target) return std::nullopt;
        for (int idx = 0; idx < 6; ++idx)
        {
            auto const s = static_cast<CritiqueSlot>(idx);
            auto const ep = CritiqueSlotEndpoints(s);
            if (ep.first == reviewer && ep.second == target) return s;
        }
        return std::nullopt;
    }

    // ------------------------------------------------------------------
    // InMemoryCouncilRepository
    // ------------------------------------------------------------------

    std::uint64_t InMemoryCouncilRepository::AllocateProjectPointOrdinal(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        auto& next = ordinals_[projectId];
        std::uint64_t const d = next;
        ++next;
        return d;
    }

    bool InMemoryCouncilRepository::SaveDecisionPoint(DecisionPointRecord const& point, std::string&)
    {
        std::lock_guard lock(mutex_);
        points_[point.decisionPointId] = point;
        return true;
    }

    std::optional<DecisionPointRecord> InMemoryCouncilRepository::GetDecisionPoint(std::string const& decisionPointId) const
    {
        std::lock_guard lock(mutex_);
        auto it = points_.find(decisionPointId);
        if (it == points_.end()) return std::nullopt;
        return it->second;
    }

    std::optional<DecisionPointRecord> InMemoryCouncilRepository::FindNonterminalByTriggerKey(std::string const& triggerKey) const
    {
        std::lock_guard lock(mutex_);
        for (auto const& [id, p] : points_)
        {
            if (!p.terminal && p.triggerKey == triggerKey) return p;
        }
        return std::nullopt;
    }

    std::vector<DecisionPointRecord> InMemoryCouncilRepository::ListDecisionPoints(std::string const& projectId) const
    {
        std::lock_guard lock(mutex_);
        std::vector<DecisionPointRecord> out;
        for (auto const& [id, p] : points_)
        {
            if (p.projectId == projectId) out.push_back(p);
        }
        std::sort(out.begin(), out.end(), [](auto const& a, auto const& b) {
            return a.projectPointOrdinal < b.projectPointOrdinal;
        });
        return out;
    }

    bool InMemoryCouncilRepository::SaveRound(CouncilRoundRecord const& round, std::string&)
    {
        std::lock_guard lock(mutex_);
        rounds_[round.roundId] = round;
        return true;
    }

    std::optional<CouncilRoundRecord> InMemoryCouncilRepository::GetRound(std::string const& roundId) const
    {
        std::lock_guard lock(mutex_);
        auto it = rounds_.find(roundId);
        if (it == rounds_.end()) return std::nullopt;
        return it->second;
    }

    std::vector<CouncilRoundRecord> InMemoryCouncilRepository::ListRoundsForPoint(std::string const& decisionPointId) const
    {
        std::lock_guard lock(mutex_);
        std::vector<CouncilRoundRecord> out;
        for (auto const& [id, r] : rounds_)
        {
            if (r.decisionPointId == decisionPointId) out.push_back(r);
        }
        std::sort(out.begin(), out.end(), [](auto const& a, auto const& b) {
            return a.roundNumber < b.roundNumber;
        });
        return out;
    }

    // ------------------------------------------------------------------
    // SqliteCouncilRepository
    // ------------------------------------------------------------------

    struct SqliteCouncilRepository::Impl
    {
        sqlite3* db{ nullptr };
        mutable std::mutex mutex;

        explicit Impl(std::string const& dbPath)
        {
            if (sqlite3_open(dbPath.c_str(), &db) != SQLITE_OK)
            {
                std::string const msg = db ? sqlite3_errmsg(db) : "Failed to open SQLite council DB.";
                if (db) { sqlite3_close(db); db = nullptr; }
                throw std::runtime_error(msg);
            }
            sqlite3_busy_timeout(db, 5000);
            Exec("PRAGMA journal_mode=WAL;");
            Exec(
                "CREATE TABLE IF NOT EXISTS project_point_counters ("
                "  project_id TEXT PRIMARY KEY,"
                "  next_ordinal INTEGER NOT NULL"
                ");"
                "CREATE TABLE IF NOT EXISTS decision_points ("
                "  decision_point_id TEXT PRIMARY KEY,"
                "  project_id TEXT NOT NULL,"
                "  project_point_ordinal INTEGER NOT NULL,"
                "  trigger_key TEXT NOT NULL,"
                "  trigger_class INTEGER NOT NULL,"
                "  normalized_subject TEXT NOT NULL,"
                "  question_en TEXT NOT NULL,"
                "  approved_epoch INTEGER NOT NULL,"
                "  context_digest TEXT NOT NULL,"
                "  affected_authority_ids_json TEXT NOT NULL,"
                "  baseline_contract_digest TEXT NOT NULL,"
                "  predecessor_decision_id TEXT NOT NULL,"
                "  terminal INTEGER NOT NULL,"
                "  terminal_outcome INTEGER NOT NULL,"
                "  current_round_number INTEGER NOT NULL,"
                "  round_ids_json TEXT NOT NULL,"
                "  created_at_utc TEXT NOT NULL,"
                "  UNIQUE(project_id, project_point_ordinal)"
                ");"
                "CREATE TABLE IF NOT EXISTS council_rounds ("
                "  round_id TEXT PRIMARY KEY,"
                "  decision_point_id TEXT NOT NULL,"
                "  project_id TEXT NOT NULL,"
                "  round_number INTEGER NOT NULL,"
                "  phase INTEGER NOT NULL,"
                "  external_outcome INTEGER NOT NULL,"
                "  payload_json TEXT NOT NULL"
                ");");
        }

        ~Impl()
        {
            if (db) sqlite3_close(db);
        }

        void Exec(char const* sql)
        {
            char* err = nullptr;
            if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK)
            {
                std::string msg = err ? err : sqlite3_errmsg(db);
                if (err) sqlite3_free(err);
                throw std::runtime_error(msg);
            }
        }

        bool BeginImmediate(std::string& errorEn)
        {
            char* err = nullptr;
            if (sqlite3_exec(db, "BEGIN IMMEDIATE;", nullptr, nullptr, &err) != SQLITE_OK)
            {
                errorEn = err ? err : sqlite3_errmsg(db);
                if (err) sqlite3_free(err);
                return false;
            }
            return true;
        }

        bool Commit(std::string& errorEn)
        {
            char* err = nullptr;
            if (sqlite3_exec(db, "COMMIT;", nullptr, nullptr, &err) != SQLITE_OK)
            {
                errorEn = err ? err : sqlite3_errmsg(db);
                if (err) sqlite3_free(err);
                sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
                return false;
            }
            return true;
        }

        void Rollback() noexcept
        {
            sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
        }
    };

    SqliteCouncilRepository::SqliteCouncilRepository(std::string const& dbPath)
        : impl_(std::make_unique<Impl>(dbPath))
    {
    }

    SqliteCouncilRepository::~SqliteCouncilRepository() = default;

    std::uint64_t SqliteCouncilRepository::AllocateProjectPointOrdinal(std::string const& projectId)
    {
        std::lock_guard lock(impl_->mutex);
        std::string err;
        if (!impl_->BeginImmediate(err)) throw std::runtime_error(err);

        std::uint64_t current = 0;
        {
            SqliteStmt q;
            if (!Prepare(impl_->db, "SELECT next_ordinal FROM project_point_counters WHERE project_id=?1;", q, err))
            {
                impl_->Rollback();
                throw std::runtime_error(err);
            }
            BindText(q.stmt, 1, projectId);
            if (sqlite3_step(q.stmt) == SQLITE_ROW)
            {
                current = static_cast<std::uint64_t>(sqlite3_column_int64(q.stmt, 0));
            }
        }

        {
            SqliteStmt up;
            if (!Prepare(impl_->db,
                "INSERT INTO project_point_counters (project_id, next_ordinal) VALUES (?1, ?2)"
                " ON CONFLICT(project_id) DO UPDATE SET next_ordinal=excluded.next_ordinal;", up, err))
            {
                impl_->Rollback();
                throw std::runtime_error(err);
            }
            BindText(up.stmt, 1, projectId);
            sqlite3_bind_int64(up.stmt, 2, static_cast<sqlite3_int64>(current + 1));
            if (sqlite3_step(up.stmt) != SQLITE_DONE)
            {
                err = sqlite3_errmsg(impl_->db);
                impl_->Rollback();
                throw std::runtime_error(err);
            }
        }

        if (!impl_->Commit(err)) throw std::runtime_error(err);
        return current;
    }

    bool SqliteCouncilRepository::SaveDecisionPoint(DecisionPointRecord const& p, std::string& errorEn)
    {
        std::lock_guard lock(impl_->mutex);
        if (!impl_->BeginImmediate(errorEn)) return false;

        SqliteStmt stmt;
        char const* sql =
            "INSERT INTO decision_points ("
            "  decision_point_id, project_id, project_point_ordinal, trigger_key, trigger_class,"
            "  normalized_subject, question_en, approved_epoch, context_digest,"
            "  affected_authority_ids_json, baseline_contract_digest, predecessor_decision_id,"
            "  terminal, terminal_outcome, current_round_number, round_ids_json, created_at_utc"
            ") VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17)"
            " ON CONFLICT(decision_point_id) DO UPDATE SET"
            "  terminal=excluded.terminal, terminal_outcome=excluded.terminal_outcome,"
            "  current_round_number=excluded.current_round_number, round_ids_json=excluded.round_ids_json;";
        if (!Prepare(impl_->db, sql, stmt, errorEn)) { impl_->Rollback(); return false; }

        BindText(stmt.stmt, 1, p.decisionPointId);
        BindText(stmt.stmt, 2, p.projectId);
        sqlite3_bind_int64(stmt.stmt, 3, static_cast<sqlite3_int64>(p.projectPointOrdinal));
        BindText(stmt.stmt, 4, p.triggerKey);
        sqlite3_bind_int(stmt.stmt, 5, static_cast<int>(p.triggerClass));
        BindText(stmt.stmt, 6, p.normalizedSubject);
        BindText(stmt.stmt, 7, p.questionEn);
        sqlite3_bind_int64(stmt.stmt, 8, static_cast<sqlite3_int64>(p.approvedEpoch));
        BindText(stmt.stmt, 9, p.contextDigest);
        BindText(stmt.stmt, 10, SerializeStringArray(p.affectedAuthorityIds));
        BindText(stmt.stmt, 11, p.baselineContractDigest);
        BindText(stmt.stmt, 12, p.predecessorDecisionId);
        sqlite3_bind_int(stmt.stmt, 13, p.terminal ? 1 : 0);
        sqlite3_bind_int(stmt.stmt, 14, static_cast<int>(p.terminalOutcome));
        sqlite3_bind_int(stmt.stmt, 15, static_cast<int>(p.currentRoundNumber));
        BindText(stmt.stmt, 16, SerializeStringArray(p.roundIds));
        BindText(stmt.stmt, 17, p.createdAtUtc);

        if (sqlite3_step(stmt.stmt) != SQLITE_DONE)
        {
            errorEn = sqlite3_errmsg(impl_->db);
            impl_->Rollback();
            return false;
        }
        return impl_->Commit(errorEn);
    }

    namespace
    {
        DecisionPointRecord ReadPointRow(sqlite3_stmt* stmt)
        {
            DecisionPointRecord p;
            p.decisionPointId = ColText(stmt, 0);
            p.projectId = ColText(stmt, 1);
            p.projectPointOrdinal = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 2));
            p.triggerKey = ColText(stmt, 3);
            p.triggerClass = static_cast<TriggerClass>(sqlite3_column_int(stmt, 4));
            p.normalizedSubject = ColText(stmt, 5);
            p.questionEn = ColText(stmt, 6);
            p.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 7));
            p.contextDigest = ColText(stmt, 8);
            {
                std::string s = ColText(stmt, 9);
                JsonCursor cur{ s, 0 };
                p.affectedAuthorityIds = cur.ReadStringArray();
            }
            p.baselineContractDigest = ColText(stmt, 10);
            p.predecessorDecisionId = ColText(stmt, 11);
            p.terminal = sqlite3_column_int(stmt, 12) != 0;
            p.terminalOutcome = static_cast<ExternalRoundOutcome>(sqlite3_column_int(stmt, 13));
            p.currentRoundNumber = static_cast<std::uint32_t>(sqlite3_column_int(stmt, 14));
            {
                std::string s = ColText(stmt, 15);
                JsonCursor cur{ s, 0 };
                p.roundIds = cur.ReadStringArray();
            }
            p.createdAtUtc = ColText(stmt, 16);
            return p;
        }
    }

    std::optional<DecisionPointRecord> SqliteCouncilRepository::GetDecisionPoint(std::string const& decisionPointId) const
    {
        std::lock_guard lock(impl_->mutex);
        SqliteStmt stmt;
        std::string err;
        char const* sql =
            "SELECT decision_point_id, project_id, project_point_ordinal, trigger_key, trigger_class,"
            " normalized_subject, question_en, approved_epoch, context_digest,"
            " affected_authority_ids_json, baseline_contract_digest, predecessor_decision_id,"
            " terminal, terminal_outcome, current_round_number, round_ids_json, created_at_utc"
            " FROM decision_points WHERE decision_point_id=?1;";
        if (!Prepare(impl_->db, sql, stmt, err)) return std::nullopt;
        BindText(stmt.stmt, 1, decisionPointId);
        if (sqlite3_step(stmt.stmt) != SQLITE_ROW) return std::nullopt;
        return ReadPointRow(stmt.stmt);
    }

    std::optional<DecisionPointRecord> SqliteCouncilRepository::FindNonterminalByTriggerKey(std::string const& triggerKey) const
    {
        std::lock_guard lock(impl_->mutex);
        SqliteStmt stmt;
        std::string err;
        char const* sql =
            "SELECT decision_point_id, project_id, project_point_ordinal, trigger_key, trigger_class,"
            " normalized_subject, question_en, approved_epoch, context_digest,"
            " affected_authority_ids_json, baseline_contract_digest, predecessor_decision_id,"
            " terminal, terminal_outcome, current_round_number, round_ids_json, created_at_utc"
            " FROM decision_points WHERE trigger_key=?1 AND terminal=0 LIMIT 1;";
        if (!Prepare(impl_->db, sql, stmt, err)) return std::nullopt;
        BindText(stmt.stmt, 1, triggerKey);
        if (sqlite3_step(stmt.stmt) != SQLITE_ROW) return std::nullopt;
        return ReadPointRow(stmt.stmt);
    }

    std::vector<DecisionPointRecord> SqliteCouncilRepository::ListDecisionPoints(std::string const& projectId) const
    {
        std::lock_guard lock(impl_->mutex);
        SqliteStmt stmt;
        std::string err;
        char const* sql =
            "SELECT decision_point_id, project_id, project_point_ordinal, trigger_key, trigger_class,"
            " normalized_subject, question_en, approved_epoch, context_digest,"
            " affected_authority_ids_json, baseline_contract_digest, predecessor_decision_id,"
            " terminal, terminal_outcome, current_round_number, round_ids_json, created_at_utc"
            " FROM decision_points WHERE project_id=?1 ORDER BY project_point_ordinal ASC;";
        std::vector<DecisionPointRecord> out;
        if (!Prepare(impl_->db, sql, stmt, err)) return out;
        BindText(stmt.stmt, 1, projectId);
        while (sqlite3_step(stmt.stmt) == SQLITE_ROW)
        {
            out.push_back(ReadPointRow(stmt.stmt));
        }
        return out;
    }

    bool SqliteCouncilRepository::SaveRound(CouncilRoundRecord const& r, std::string& errorEn)
    {
        std::lock_guard lock(impl_->mutex);
        if (!impl_->BeginImmediate(errorEn)) return false;

        SqliteStmt stmt;
        char const* sql =
            "INSERT INTO council_rounds ("
            "  round_id, decision_point_id, project_id, round_number, phase, external_outcome, payload_json"
            ") VALUES (?1,?2,?3,?4,?5,?6,?7)"
            " ON CONFLICT(round_id) DO UPDATE SET"
            "  phase=excluded.phase, external_outcome=excluded.external_outcome, payload_json=excluded.payload_json;";
        if (!Prepare(impl_->db, sql, stmt, errorEn)) { impl_->Rollback(); return false; }

        BindText(stmt.stmt, 1, r.roundId);
        BindText(stmt.stmt, 2, r.decisionPointId);
        BindText(stmt.stmt, 3, r.projectId);
        sqlite3_bind_int(stmt.stmt, 4, static_cast<int>(r.roundNumber));
        sqlite3_bind_int(stmt.stmt, 5, static_cast<int>(r.phase));
        sqlite3_bind_int(stmt.stmt, 6, static_cast<int>(r.externalOutcome));
        BindText(stmt.stmt, 7, SerializeRound(r));

        if (sqlite3_step(stmt.stmt) != SQLITE_DONE)
        {
            errorEn = sqlite3_errmsg(impl_->db);
            impl_->Rollback();
            return false;
        }
        return impl_->Commit(errorEn);
    }

    std::optional<CouncilRoundRecord> SqliteCouncilRepository::GetRound(std::string const& roundId) const
    {
        std::lock_guard lock(impl_->mutex);
        SqliteStmt stmt;
        std::string err;
        char const* sql = "SELECT payload_json FROM council_rounds WHERE round_id=?1;";
        if (!Prepare(impl_->db, sql, stmt, err)) return std::nullopt;
        BindText(stmt.stmt, 1, roundId);
        if (sqlite3_step(stmt.stmt) != SQLITE_ROW) return std::nullopt;
        return DeserializeRound(ColText(stmt.stmt, 0));
    }

    std::vector<CouncilRoundRecord> SqliteCouncilRepository::ListRoundsForPoint(std::string const& decisionPointId) const
    {
        std::lock_guard lock(impl_->mutex);
        SqliteStmt stmt;
        std::string err;
        char const* sql = "SELECT payload_json FROM council_rounds WHERE decision_point_id=?1 ORDER BY round_number ASC;";
        std::vector<CouncilRoundRecord> out;
        if (!Prepare(impl_->db, sql, stmt, err)) return out;
        BindText(stmt.stmt, 1, decisionPointId);
        while (sqlite3_step(stmt.stmt) == SQLITE_ROW)
        {
            out.push_back(DeserializeRound(ColText(stmt.stmt, 0)));
        }
        return out;
    }

    // ------------------------------------------------------------------
    // CouncilEngine Static Logic
    // ------------------------------------------------------------------

    CouncilEngine::CouncilEngine(ICouncilRepository& repository)
        : repo_(repository)
    {
    }

    RoleAssignment CouncilEngine::ComputeRoles(
        std::uint64_t projectPointOrdinal,
        std::uint32_t roundNumber)
    {
        std::uint32_t const safeRound = roundNumber == 0 ? 1 : roundNumber;
        std::size_t const i = static_cast<std::size_t>((projectPointOrdinal + safeRound - 1) % 3);
        RoleAssignment r;
        r.projectPointOrdinal = projectPointOrdinal;
        r.roundNumber = safeRound;
        r.chairProposer = CliAtIndex(i);
        r.skeptic = CliAtIndex((i + 1) % 3);
        r.verifier = CliAtIndex((i + 2) % 3);
        std::ostringstream os;
        os << "{"
           << "\"d\":\"" << projectPointOrdinal << "\","
           << "\"r\":" << safeRound << ","
           << "\"chair\":" << JsonQuote(gateway::CliKey(r.chairProposer)) << ","
           << "\"skeptic\":" << JsonQuote(gateway::CliKey(r.skeptic)) << ","
           << "\"verifier\":" << JsonQuote(gateway::CliKey(r.verifier))
           << "}";
        r.assignmentDigest = ComputeJcsSha256(os.str()).value_or(std::string{});
        return r;
    }

    std::optional<std::string> CouncilEngine::ComputeTriggerKey(CreateDecisionPointRequest const& req)
    {
        std::ostringstream os;
        os << "{"
           << "\"project_id\":" << JsonQuote(req.projectId) << ","
           << "\"approved_epoch\":\"" << req.approvedEpoch << "\","
           << "\"trigger_class\":" << JsonQuote(TriggerClassText(req.triggerClass)) << ","
           << "\"normalized_subject\":" << JsonQuote(req.normalizedSubject) << ","
           << "\"affected_authority_ids\":" << SortedUniqueJsonArray(req.affectedAuthorityIds) << ","
           << "\"baseline_contract_digest\":" << JsonQuote(req.baselineContractDigest)
           << "}";
        return ComputeJcsSha256(os.str());
    }

    bool CouncilEngine::ValidateCouncilEnglishProse(
        std::string_view text,
        std::vector<std::string> const& allowedTechnicalTokens)
    {
        std::vector<std::string> tokens = {
            "kilo-code", "claude-code", "hermes",
            "WinUI", "WinUI3", "SQLite", "winsqlite3", "C++20", "SHA-256", "MCF-v2", "WAL", "OS", "UTF-8",
            "HARD_LOCK", "SOFT_DECISION", "JSON", "API", "CLI", "XAML", "UI", "UX"
        };
        tokens.insert(tokens.end(), allowedTechnicalTokens.begin(), allowedTechnicalTokens.end());
        return mayasaba::IsEnglishAgentProse(text, tokens);
    }

    bool CouncilEngine::IsHollowOrAckCritique(CritiqueInput const& input)
    {
        if (input.isAckOnly) return true;
        if (input.summaryEn.size() < 12) return true;
        std::string const lower = ToLowerAscii(input.summaryEn);
        static constexpr char const* kHollowPhrases[] = {
            "ack", "lgtm", "looks good", "approved", "agree", "no comment",
            "ok", "okay", "same", "ditto", "pass"
        };
        for (char const* phrase : kHollowPhrases)
        {
            if (lower == phrase) return true;
        }
        // Substantive critique must also provide a failure condition or falsifiable check
        // (or explicit no-defect rationale in failureConditionEn/falsifiableCheckEn).
        if (input.failureConditionEn.empty() && input.falsifiableCheckEn.empty())
        {
            return true;
        }
        return false;
    }

    ComputedEvidenceGrade CouncilEngine::GradeClaim(
        ClaimInput const& claim,
        std::vector<EvidenceRecord> const& evidenceStore)
    {
        // Agent-supplied grades are never trusted; grade is computed solely from
        // actual controller-recorded EvidenceRecord / authority state.
        if (claim.classification == ClaimClassification::Assumption)
        {
            return ComputedEvidenceGrade::Assumption;
        }
        if (claim.classification == ClaimClassification::AuthoritativeConstraint ||
            claim.classification == ClaimClassification::UserPreference)
        {
            return claim.authorityId.empty() && claim.sourceIds.empty()
                ? ComputedEvidenceGrade::Assumption
                : ComputedEvidenceGrade::Cited;
        }
        if (claim.sourceIds.empty()) return ComputedEvidenceGrade::Assumption;

        bool anyVerified = false;
        bool anyCited = false;
        for (auto const& srcId : claim.sourceIds)
        {
            for (auto const& ev : evidenceStore)
            {
                if (ev.evidenceId == srcId && ev.state == EvidenceState::Supported)
                {
                    anyCited = true;
                    if (ev.controllerVerified) anyVerified = true;
                }
            }
        }
        if (anyVerified) return ComputedEvidenceGrade::Verified;
        if (anyCited) return ComputedEvidenceGrade::Cited;
        return ComputedEvidenceGrade::Assumption;
    }

    std::optional<std::string> CouncilEngine::ComputePositionDigest(FrozenPosition const& pos)
    {
        std::ostringstream os;
        os << "{"
           << "\"cli\":" << JsonQuote(gateway::CliKey(pos.cli)) << ","
           << "\"approved_epoch\":\"" << pos.approvedEpoch << "\","
           << "\"context_digest\":" << JsonQuote(pos.contextDigest) << ","
           << "\"proposed_option_id\":" << JsonQuote(pos.proposedOptionId) << ","
           << "\"affected_requirement_ids\":" << SortedUniqueJsonArray(pos.affectedRequirementIds) << ","
           << "\"claims\":[";
        for (std::size_t i = 0; i < pos.claims.size(); ++i)
        {
            auto const& c = pos.claims[i];
            if (i > 0) os << ",";
            os << "{"
               << "\"claim_id\":" << JsonQuote(c.claimId) << ","
               << "\"classification\":" << JsonQuote(ClaimClassificationText(c.classification)) << ","
               << "\"load_bearing\":" << (c.loadBearing ? "true" : "false") << ","
               << "\"source_ids\":" << SortedUniqueJsonArray(c.sourceIds)
               << "}";
        }
        os << "]}";
        return ComputeJcsSha256(os.str());
    }

    std::optional<std::string> CouncilEngine::ComputeComparablePositionDigest(
        std::vector<FrozenPosition> const& positions,
        std::vector<PositionRevision> const& revisions)
    {
        // Comparable-position equality per C08: sorted canonical position IDs,
        // normative claims, dispositions, affected authority IDs, and evidence digests;
        // narrative wording and confidence are excluded.
        std::vector<FrozenPosition> sorted = positions;
        std::sort(sorted.begin(), sorted.end(), [](auto const& a, auto const& b) {
            return CliIndex(a.cli) < CliIndex(b.cli);
        });

        std::ostringstream os;
        os << "[";
        for (std::size_t i = 0; i < sorted.size(); ++i)
        {
            auto const& p = sorted[i];
            // Apply latest revision claims if revised in this round
            std::vector<ClaimQualityRecord> const* effectiveClaims = &p.claims;
            for (auto const& rev : revisions)
            {
                if (rev.predecessorPositionId == p.positionId)
                {
                    effectiveClaims = &rev.claims;
                }
            }
            if (i > 0) os << ",";
            os << "{"
               << "\"cli\":" << JsonQuote(gateway::CliKey(p.cli)) << ","
               << "\"proposed_option_id\":" << JsonQuote(p.proposedOptionId) << ","
               << "\"affected_requirement_ids\":" << SortedUniqueJsonArray(p.affectedRequirementIds) << ","
               << "\"claims\":[";
            std::vector<ClaimQualityRecord> sortedClaims = *effectiveClaims;
            std::sort(sortedClaims.begin(), sortedClaims.end(), [](auto const& a, auto const& b) {
                if (a.classification != b.classification) return a.classification < b.classification;
                return a.sourceIds < b.sourceIds;
            });
            for (std::size_t j = 0; j < sortedClaims.size(); ++j)
            {
                auto const& c = sortedClaims[j];
                if (j > 0) os << ",";
                os << "{"
                   << "\"classification\":" << JsonQuote(ClaimClassificationText(c.classification)) << ","
                   << "\"load_bearing\":" << (c.loadBearing ? "true" : "false") << ","
                   << "\"source_ids\":" << SortedUniqueJsonArray(c.sourceIds) << ","
                   << "\"authority_id\":" << JsonQuote(c.authorityId)
                   << "}";
            }
            os << "]}";
        }
        os << "]";
        return ComputeJcsSha256(os.str());
    }

    std::optional<std::string> CouncilEngine::ComputeCoverageDigest(
        std::vector<DirectedCritiqueCoverage> const& matrix)
    {
        std::vector<DirectedCritiqueCoverage> sorted = matrix;
        std::sort(sorted.begin(), sorted.end(), [](auto const& a, auto const& b) {
            return static_cast<int>(a.slot) < static_cast<int>(b.slot);
        });
        std::ostringstream os;
        os << "[";
        for (std::size_t i = 0; i < sorted.size(); ++i)
        {
            auto const& m = sorted[i];
            if (i > 0) os << ",";
            os << "{"
               << "\"slot\":" << JsonQuote(CritiqueSlotText(m.slot)) << ","
               << "\"critique_id\":" << JsonQuote(m.critiqueId) << ","
               << "\"target_position_id\":" << JsonQuote(m.targetPositionId) << ","
               << "\"target_claim_ids\":" << SortedUniqueJsonArray(m.targetClaimIds) << ","
               << "\"context_digest\":" << JsonQuote(m.contextDigest) << ","
               << "\"disposition\":" << JsonQuote(CritiqueDispositionText(m.disposition)) << ","
               << "\"evidence_ids\":" << SortedUniqueJsonArray(m.evidenceIds) << ","
               << "\"tradeoff_ids\":" << SortedUniqueJsonArray(m.tradeoffIds) << ","
               << "\"successor_revision_id\":" << JsonQuote(m.successorRevisionId) << ","
               << "\"factual_question_id\":" << JsonQuote(m.factualQuestionId)
               << "}";
        }
        os << "]";
        return ComputeJcsSha256(os.str());
    }

    std::optional<std::string> CouncilEngine::ComputeSynthesisDigest(SynthesisRecord const& syn)
    {
        std::ostringstream os;
        os << "{"
           << "\"decision_point_id\":" << JsonQuote(syn.decisionPointId) << ","
           << "\"round_id\":" << JsonQuote(syn.roundId) << ","
           << "\"chair\":" << JsonQuote(gateway::CliKey(syn.chairCli)) << ","
           << "\"approved_epoch\":\"" << syn.approvedEpoch << "\","
           << "\"context_digest\":" << JsonQuote(syn.contextDigest) << ","
           << "\"surviving_position_ids\":" << SortedUniqueJsonArray(syn.survivingPositionIds) << ","
           << "\"summary_en\":" << JsonQuote(syn.summaryEn) << ","
           << "\"rationale_en\":" << JsonQuote(syn.rationaleEn) << ","
           << "\"proposed_resolution_en\":" << JsonQuote(syn.proposedResolutionEn) << ","
           << "\"coverage_digest\":" << JsonQuote(syn.coverageDigest) << ","
           << "\"revision_number\":" << syn.revisionNumber
           << "}";
        return ComputeJcsSha256(os.str());
    }

    DecisionEvaluationMatrix CouncilEngine::BuildEvaluationMatrix(CouncilRoundRecord const& round)
    {
        DecisionEvaluationMatrix matrix;
        matrix.decisionPointId = round.decisionPointId;
        matrix.roundId = round.roundId;
        matrix.contextDigest = round.contextDigest;

        std::unordered_set<std::string> seenOptions;
        for (auto const& p : round.proposals)
        {
            std::string optId = p.proposedOptionId.empty() ? p.positionId : p.proposedOptionId;
            if (!seenOptions.insert(optId).second) continue;

            DecisionEvaluationAlternative alt;
            alt.optionId = optId;
            alt.titleEn = p.optionTitleEn.empty() ? p.rationaleEn : p.optionTitleEn;
            alt.originatingPositionId = p.positionId;
            alt.expectedCostEn = p.expectedCostEn;
            alt.risksEn = p.risksEn;
            alt.reversibilityEn = p.reversibilityEn;
            matrix.alternatives.push_back(std::move(alt));
        }

        std::ostringstream os;
        os << "{\"decision_point_id\":" << JsonQuote(matrix.decisionPointId)
           << ",\"round_id\":" << JsonQuote(matrix.roundId)
           << ",\"alternatives\":[";
        for (std::size_t i = 0; i < matrix.alternatives.size(); ++i)
        {
            if (i > 0) os << ",";
            os << JsonQuote(matrix.alternatives[i].optionId);
        }
        os << "]}";
        matrix.matrixDigest = ComputeJcsSha256(os.str()).value_or(std::string{});
        return matrix;
    }

    EscalationPacket CouncilEngine::BuildEscalationPacket(
        DecisionPointRecord const& point,
        CouncilRoundRecord const& round,
        std::vector<std::string> const& optionIds,
        std::vector<std::string> const& tradeoffIds,
        std::vector<std::string> const& evidenceIds)
    {
        EscalationPacket pkt;
        pkt.decisionPointId = point.decisionPointId;
        pkt.roundId = round.roundId;
        pkt.questionEn = point.questionEn;
        pkt.timeoutBehavior = "PAUSE";

        std::string hermesStance = "UNSPECIFIED";
        std::string kiloStance = "UNSPECIFIED";
        std::string claudeStance = "UNSPECIFIED";
        for (auto const& p : round.proposals)
        {
            pkt.competingPositionIds.push_back(p.positionId);
            std::string const label = p.optionTitleEn.empty() ? p.proposedOptionId : p.optionTitleEn;
            if (p.cli == gateway::Cli::Hermes) hermesStance = label;
            else if (p.cli == gateway::Cli::KiloCode) kiloStance = label;
            else if (p.cli == gateway::Cli::ClaudeCode) claudeStance = label;
        }

        std::unordered_set<std::string> reqIds;
        for (auto const& p : round.proposals)
        {
            for (auto const& rid : p.affectedRequirementIds) reqIds.insert(rid);
        }
        if (reqIds.empty()) reqIds.insert(point.normalizedSubject);

        for (auto const& rid : reqIds)
        {
            ConflictMatrixEntry entry;
            entry.requirementOrSubjectId = rid;
            entry.hermesStance = hermesStance;
            entry.kiloCodeStance = kiloStance;
            entry.claudeCodeStance = claudeStance;
            entry.conflictSummaryEn = "Material trade-off requires explicit user authorization; agent majority is non-binding.";
            pkt.conflictMatrix.push_back(std::move(entry));
        }

        if (round.synthesis.has_value())
        {
            pkt.advisoryRecommendationEn = round.synthesis->proposedResolutionEn;
        }
        else if (!round.proposals.empty())
        {
            pkt.advisoryRecommendationEn = "Select one authorized alternative; timeout pauses without assent.";
        }

        pkt.choicePacket.decisionPointId = point.decisionPointId;
        pkt.choicePacket.packetKind = "USER_CHOICE";
        pkt.choicePacket.questionEn = point.questionEn;
        pkt.choicePacket.optionIds = optionIds;
        if (pkt.choicePacket.optionIds.size() < 2)
        {
            for (auto const& p : round.proposals)
            {
                std::string const id = p.proposedOptionId.empty() ? p.positionId : p.proposedOptionId;
                if (std::find(pkt.choicePacket.optionIds.begin(), pkt.choicePacket.optionIds.end(), id) ==
                    pkt.choicePacket.optionIds.end())
                {
                    pkt.choicePacket.optionIds.push_back(id);
                }
            }
        }
        pkt.choicePacket.tradeoffIds = tradeoffIds;
        pkt.choicePacket.sourceEvidenceIds = evidenceIds;
        pkt.choicePacket.scopeDigest = round.contextDigest;
        pkt.choicePacket.nextActionEn = "Submit explicit user choice via Chat contribution.";
        return pkt;
    }

    // ------------------------------------------------------------------
    // CouncilEngine State Transitions
    // ------------------------------------------------------------------

    CreateDecisionPointResult CouncilEngine::CreateCouncilPoint(CreateDecisionPointRequest const& req)
    {
        std::lock_guard lock(mutex_);
        CreateDecisionPointResult res;

        if (req.triggerClass == TriggerClass::NonMaterial)
        {
            res.errorCode = "NON_MATERIAL_TRIGGER";
            res.messageEn = "Non-material trigger cannot open a FULL council decision point.";
            return res;
        }
        if (req.projectId.empty() || req.normalizedSubject.empty() ||
            req.questionEn.empty() || req.contextDigest.empty())
        {
            res.errorCode = "SCHEMA_INVALID";
            res.messageEn = "Decision point creation requires project, normalized subject, question, and context digest.";
            return res;
        }

        auto const triggerKeyOpt = ComputeTriggerKey(req);
        if (!triggerKeyOpt)
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = "Failed to compute canonical D-04 trigger key.";
            return res;
        }

        if (auto existing = repo_.FindNonterminalByTriggerKey(*triggerKeyOpt))
        {
            res.ok = true;
            res.duplicate = true;
            res.point = *existing;
            if (!existing->roundIds.empty())
            {
                res.initialRound = repo_.GetRound(existing->roundIds.back());
            }
            res.messageEn = "Deduplicated to existing nonterminal FULL council decision point.";
            return res;
        }

        std::uint64_t const d = repo_.AllocateProjectPointOrdinal(req.projectId);
        std::string const now = UtcTimestampNow();

        DecisionPointRecord point;
        point.decisionPointId = NewUuid();
        point.projectId = req.projectId;
        point.projectPointOrdinal = d;
        point.triggerKey = *triggerKeyOpt;
        point.triggerClass = req.triggerClass;
        point.normalizedSubject = req.normalizedSubject;
        point.questionEn = req.questionEn;
        point.approvedEpoch = req.approvedEpoch;
        point.contextDigest = req.contextDigest;
        point.affectedAuthorityIds = req.affectedAuthorityIds;
        point.baselineContractDigest = req.baselineContractDigest;
        point.predecessorDecisionId = req.predecessorDecisionId;
        point.currentRoundNumber = 1;
        point.createdAtUtc = now;

        CouncilRoundRecord round;
        round.roundId = NewUuid();
        round.decisionPointId = point.decisionPointId;
        round.projectId = point.projectId;
        round.projectPointOrdinal = d;
        round.roundNumber = 1;
        round.approvedEpoch = req.approvedEpoch;
        round.contextDigest = req.contextDigest;
        round.baselineContextDigest = req.contextDigest;
        round.roles = ComputeRoles(d, 1);
        round.phase = CouncilRoundPhase::Allocated;
        round.createdAtUtc = now;
        round.updatedAtUtc = now;

        point.roundIds.push_back(round.roundId);

        std::string err;
        if (!repo_.SaveDecisionPoint(point, err) || !repo_.SaveRound(round, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }

        res.ok = true;
        res.point = std::move(point);
        res.initialRound = std::move(round);
        res.messageEn = "FULL council decision point created with atomic project-local ordinal.";
        return res;
    }

    RoundOperationResult CouncilEngine::BeginProposalCollection(
        std::string const& roundId,
        std::array<SessionBaselineProof, gateway::kCliCount> const& baselines)
    {
        std::lock_guard lock(mutex_);
        RoundOperationResult res;
        auto roundOpt = repo_.GetRound(roundId);
        if (!roundOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Council round not found.";
            return res;
        }
        CouncilRoundRecord round = *roundOpt;
        if (round.phase != CouncilRoundPhase::Allocated)
        {
            res.errorCode = "ILLEGAL_STATE";
            res.messageEn = "Proposal collection can only start from ALLOCATED phase.";
            return res;
        }

        // Strictly require ALL THREE CLIs (Hermes, Kilo Code, Claude Code) synchronized
        // on the exact current (approvedEpoch, contextDigest). No 1- or 2-agent fallback!
        std::array<bool, 3> seen{ false, false, false };
        for (auto const& b : baselines)
        {
            std::size_t const idx = CliIndex(b.cli);
            if (!b.synchronized || b.sessionId.empty() ||
                b.approvedEpoch != round.approvedEpoch ||
                b.contextDigest != round.contextDigest)
            {
                res.errorCode = "BLOCKED_MISSING_PARTICIPANT";
                res.messageEn = std::string("Participant ") + gateway::CliKey(b.cli) +
                    " lacks synchronized baseline for FULL council round; reduced quorum is prohibited.";
                return res;
            }
            seen[idx] = true;
        }
        if (!seen[0] || !seen[1] || !seen[2])
        {
            res.errorCode = "BLOCKED_MISSING_PARTICIPANT";
            res.messageEn = "FULL council requires all three CLIs (hermes, kilo-code, claude-code).";
            return res;
        }

        round.phase = CouncilRoundPhase::CollectingProposals;
        round.updatedAtUtc = UtcTimestampNow();

        std::string err;
        if (!repo_.SaveRound(round, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        res.ok = true;
        res.round = std::move(round);
        res.messageEn = "FULL council proposal collection started across all three CLIs.";
        return res;
    }

    RoundOperationResult CouncilEngine::SubmitProposal(
        std::string const& roundId,
        CouncilProposalInput const& input)
    {
        std::lock_guard lock(mutex_);
        RoundOperationResult res;
        auto roundOpt = repo_.GetRound(roundId);
        if (!roundOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Council round not found.";
            return res;
        }
        CouncilRoundRecord round = *roundOpt;
        if (round.phase != CouncilRoundPhase::CollectingProposals)
        {
            res.errorCode = "ILLEGAL_STATE";
            res.messageEn = "Round is not accepting proposals.";
            return res;
        }
        if (input.origin != SubmissionOrigin::CouncilChannel)
        {
            res.errorCode = "CONVERSATIONAL_SUBSTITUTE_FORBIDDEN";
            res.messageEn = "Conversational responses or peer reviews cannot satisfy FULL council proposals.";
            return res;
        }
        if (input.approvedEpoch != round.approvedEpoch || input.contextDigest != round.contextDigest)
        {
            res.errorCode = "EPOCH_MISMATCH";
            res.messageEn = "Proposal epoch or context digest does not match active round baseline.";
            return res;
        }
        if (input.sessionId.empty() || input.claims.empty())
        {
            res.errorCode = "SCHEMA_INVALID";
            res.messageEn = "Council proposal requires session identity and at least one classified claim.";
            return res;
        }
        if (!ValidateCouncilEnglishProse(input.rationaleEn, input.allowedTechnicalTokens))
        {
            res.errorCode = "LANGUAGE_ADMISSION_BLOCKED";
            res.messageEn = "Proposal rationale failed fail-closed English prose gate.";
            return res;
        }
        for (auto const& c : input.claims)
        {
            if (!c.statementEn.empty() && !ValidateCouncilEnglishProse(c.statementEn, input.allowedTechnicalTokens))
            {
                res.errorCode = "LANGUAGE_ADMISSION_BLOCKED";
                res.messageEn = "Proposal claim statement failed fail-closed English prose gate.";
                return res;
            }
        }
        for (auto const& existing : round.proposals)
        {
            if (existing.cli == input.cli)
            {
                res.errorCode = "DUPLICATE_IDENTICAL";
                res.messageEn = "Duplicate proposal from same CLI in the same round.";
                return res;
            }
        }

        // Round > 1 on unchanged baseline requires explicit reaffirmation or revision link.
        if (round.roundNumber > 1 && round.contextDigest == round.baselineContextDigest)
        {
            if (!input.isReaffirmationOrRevision || input.predecessorPositionId.empty())
            {
                res.errorCode = "PRECONDITION_FAILED";
                res.messageEn = "Subsequent round on unchanged context requires explicit reaffirmation or predecessor-linked revision.";
                return res;
            }
        }

        FrozenPosition pos;
        pos.positionId = NewUuid();
        pos.decisionPointId = round.decisionPointId;
        pos.roundId = round.roundId;
        pos.cli = input.cli;
        pos.sessionId = input.sessionId;
        pos.approvedEpoch = input.approvedEpoch;
        pos.contextDigest = input.contextDigest;
        pos.predecessorPositionId = input.predecessorPositionId;
        pos.proposedOptionId = input.proposedOptionId.empty() ? pos.positionId : input.proposedOptionId;
        pos.optionTitleEn = input.optionTitleEn;
        pos.rationaleEn = input.rationaleEn;
        pos.expectedCostEn = input.expectedCostEn;
        pos.risksEn = input.risksEn;
        pos.reversibilityEn = input.reversibilityEn;
        pos.affectedRequirementIds = input.affectedRequirementIds;
        pos.frozenAtUtc = UtcTimestampNow();

        for (auto const& cIn : input.claims)
        {
            ClaimQualityRecord cq;
            cq.claimId = cIn.claimId.empty() ? NewUuid() : cIn.claimId;
            cq.positionId = pos.positionId;
            cq.contextDigest = round.contextDigest;
            cq.classification = cIn.classification;
            cq.loadBearing = cIn.loadBearing;
            cq.evidenceState = cIn.evidenceState;
            cq.computedGrade = ComputedEvidenceGrade::Assumption;
            cq.sourceIds = cIn.sourceIds;
            cq.premiseClaimIds = cIn.premiseClaimIds;
            cq.contradictingEvidenceIds = cIn.contradictingEvidenceIds;
            cq.authorityId = cIn.authorityId;
            cq.inferenceRule = cIn.inferenceRule;
            cq.adequacyNote = cIn.adequacyNote;
            cq.statementEn = cIn.statementEn;
            pos.claims.push_back(std::move(cq));
        }

        auto const posDigestOpt = ComputePositionDigest(pos);
        if (!posDigestOpt)
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = "Failed to compute canonical position digest.";
            return res;
        }
        pos.positionDigest = *posDigestOpt;
        round.proposals.push_back(std::move(pos));
        round.updatedAtUtc = UtcTimestampNow();

        std::string err;
        if (!repo_.SaveRound(round, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        res.ok = true;
        res.round = std::move(round);
        res.messageEn = "Independent proposal recorded prior to peer disclosure.";
        return res;
    }

    std::vector<FrozenPosition> CouncilEngine::GetDisclosedProposals(std::string const& roundId) const
    {
        auto roundOpt = repo_.GetRound(roundId);
        if (!roundOpt || !roundOpt->proposalsDisclosed) return {};
        return roundOpt->proposals;
    }

    RoundOperationResult CouncilEngine::FreezeProposalsAndAssignCritiques(std::string const& roundId)
    {
        std::lock_guard lock(mutex_);
        RoundOperationResult res;
        auto roundOpt = repo_.GetRound(roundId);
        if (!roundOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Council round not found.";
            return res;
        }
        CouncilRoundRecord round = *roundOpt;
        if (round.phase != CouncilRoundPhase::CollectingProposals)
        {
            res.errorCode = "ILLEGAL_STATE";
            res.messageEn = "Can only freeze proposals from COLLECTING_PROPOSALS phase.";
            return res;
        }
        if (round.proposals.size() != 3)
        {
            res.errorCode = "BLOCKED_MISSING_PARTICIPANT";
            res.messageEn = "Cannot freeze proposals: FULL council requires all three independent proposals.";
            return res;
        }

        std::unordered_map<int, std::string> posByCli;
        for (auto const& p : round.proposals)
        {
            posByCli[static_cast<int>(p.cli)] = p.positionId;
        }
        if (posByCli.size() != 3)
        {
            res.errorCode = "BLOCKED_MISSING_PARTICIPANT";
            res.messageEn = "Distinct proposals from all three CLIs are required.";
            return res;
        }

        std::ostringstream fp;
        fp << "[";
        for (int idx = 0; idx < 3; ++idx)
        {
            if (idx > 0) fp << ",";
            for (auto const& p : round.proposals)
            {
                if (static_cast<int>(p.cli) == idx) fp << JsonQuote(p.positionDigest);
            }
        }
        fp << "]";
        round.frozenProposalDigest = ComputeJcsSha256(fp.str()).value_or(std::string{});
        round.proposalsDisclosed = true;
        round.critiqueAssignments.clear();

        // Assign all 6 directed critiques (every CLI critiques both peers, never self).
        for (int sIdx = 0; sIdx < 6; ++sIdx)
        {
            auto const slot = static_cast<CritiqueSlot>(sIdx);
            auto const endpoints = CritiqueSlotEndpoints(slot);
            DirectedCritiqueAssignment assign;
            assign.assignmentId = NewUuid();
            assign.slot = slot;
            assign.reviewerCli = endpoints.first;
            assign.targetCli = endpoints.second;
            assign.targetPositionId = posByCli[static_cast<int>(endpoints.second)];
            assign.completed = false;
            round.critiqueAssignments.push_back(std::move(assign));
        }

        round.phase = CouncilRoundPhase::CollectingCritiques;
        round.updatedAtUtc = UtcTimestampNow();

        std::string err;
        if (!repo_.SaveRound(round, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        res.ok = true;
        res.round = std::move(round);
        res.messageEn = "All three proposals frozen and six directed critique assignments created.";
        return res;
    }

    RoundOperationResult CouncilEngine::SubmitDirectedCritique(
        std::string const& roundId,
        CritiqueInput const& input,
        std::vector<EvidenceRecord> const&)
    {
        std::lock_guard lock(mutex_);
        RoundOperationResult res;
        auto roundOpt = repo_.GetRound(roundId);
        if (!roundOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Council round not found.";
            return res;
        }
        CouncilRoundRecord round = *roundOpt;
        if (round.phase != CouncilRoundPhase::CollectingCritiques)
        {
            res.errorCode = "ILLEGAL_STATE";
            res.messageEn = "Round is not collecting critiques.";
            return res;
        }
        if (input.origin != SubmissionOrigin::CouncilChannel)
        {
            res.errorCode = "CONVERSATIONAL_SUBSTITUTE_FORBIDDEN";
            res.messageEn = "Conversational peer reviews cannot substitute for FULL council directed critiques.";
            return res;
        }
        if (input.reviewerCli == input.targetCli)
        {
            res.errorCode = "SCHEMA_INVALID";
            res.messageEn = "Self-critique is forbidden in FULL council.";
            return res;
        }
        if (input.approvedEpoch != round.approvedEpoch || input.contextDigest != round.contextDigest)
        {
            res.errorCode = "EPOCH_MISMATCH";
            res.messageEn = "Directed critique targets a stale epoch or context digest.";
            return res;
        }
        if (IsHollowOrAckCritique(input))
        {
            res.errorCode = "PARTICIPATION_INCOMPLETE";
            res.messageEn = "Hollow ACK or empty agreement cannot satisfy a mandatory directed critique.";
            return res;
        }
        if (!ValidateCouncilEnglishProse(input.summaryEn, input.allowedTechnicalTokens) ||
            (!input.failureConditionEn.empty() && !ValidateCouncilEnglishProse(input.failureConditionEn, input.allowedTechnicalTokens)) ||
            (!input.falsifiableCheckEn.empty() && !ValidateCouncilEnglishProse(input.falsifiableCheckEn, input.allowedTechnicalTokens)))
        {
            res.errorCode = "LANGUAGE_ADMISSION_BLOCKED";
            res.messageEn = "Directed critique failed fail-closed English prose gate.";
            return res;
        }
        if (input.targetClaimIds.empty())
        {
            res.errorCode = "SCHEMA_INVALID";
            res.messageEn = "Directed critique must reference at least one target claim ID.";
            return res;
        }

        auto const slotOpt = FindCritiqueSlot(input.reviewerCli, input.targetCli);
        if (!slotOpt)
        {
            res.errorCode = "SCHEMA_INVALID";
            res.messageEn = "Invalid directed critique edge.";
            return res;
        }

        DirectedCritiqueAssignment* targetAssign = nullptr;
        for (auto& a : round.critiqueAssignments)
        {
            if (a.slot == *slotOpt) { targetAssign = &a; break; }
        }
        if (!targetAssign)
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = "Directed critique assignment not found.";
            return res;
        }
        if (targetAssign->targetPositionId != input.targetPositionId)
        {
            res.errorCode = "STALE_VERSION";
            res.messageEn = "Critique target position ID does not match the frozen assigned proposal.";
            return res;
        }
        if (targetAssign->completed)
        {
            res.errorCode = "DUPLICATE_IDENTICAL";
            res.messageEn = "Directed critique slot already completed.";
            return res;
        }

        // Verify targetClaimIds exist on the frozen target position
        FrozenPosition const* targetPos = nullptr;
        for (auto const& p : round.proposals)
        {
            if (p.positionId == input.targetPositionId) { targetPos = &p; break; }
        }
        if (!targetPos)
        {
            res.errorCode = "STALE_VERSION";
            res.messageEn = "Frozen target position not found.";
            return res;
        }
        for (auto const& cid : input.targetClaimIds)
        {
            bool foundClaim = false;
            for (auto const& c : targetPos->claims)
            {
                if (c.claimId == cid) { foundClaim = true; break; }
            }
            if (!foundClaim)
            {
                res.errorCode = "SCHEMA_INVALID";
                res.messageEn = "Critique references a claim ID not present on the frozen target position.";
                return res;
            }
        }

        CritiqueRecord rec;
        rec.critiqueId = NewUuid();
        rec.assignmentId = targetAssign->assignmentId;
        rec.slot = *slotOpt;
        rec.reviewerCli = input.reviewerCli;
        rec.targetCli = input.targetCli;
        rec.targetPositionId = input.targetPositionId;
        rec.targetClaimIds = input.targetClaimIds;
        rec.contextDigest = input.contextDigest;
        rec.blocksPositiveResult = input.blocksPositiveResult;
        rec.summaryEn = input.summaryEn;
        rec.failureConditionEn = input.failureConditionEn;
        rec.falsifiableCheckEn = input.falsifiableCheckEn;
        rec.evidenceIds = input.evidenceIds;
        rec.createdAtUtc = UtcTimestampNow();

        std::ostringstream os;
        os << "{"
           << "\"slot\":" << JsonQuote(CritiqueSlotText(rec.slot)) << ","
           << "\"target_position_id\":" << JsonQuote(rec.targetPositionId) << ","
           << "\"target_claim_ids\":" << SortedUniqueJsonArray(rec.targetClaimIds) << ","
           << "\"context_digest\":" << JsonQuote(rec.contextDigest) << ","
           << "\"summary_en\":" << JsonQuote(rec.summaryEn)
           << "}";
        rec.critiqueDigest = ComputeJcsSha256(os.str()).value_or(std::string{});

        targetAssign->completed = true;
        targetAssign->critiqueId = rec.critiqueId;
        round.critiques.push_back(std::move(rec));
        round.updatedAtUtc = UtcTimestampNow();

        std::string err;
        if (!repo_.SaveRound(round, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        res.ok = true;
        res.round = std::move(round);
        res.messageEn = "Directed critique recorded.";
        return res;
    }

    RoundOperationResult CouncilEngine::CloseCritiques(std::string const& roundId)
    {
        std::lock_guard lock(mutex_);
        RoundOperationResult res;
        auto roundOpt = repo_.GetRound(roundId);
        if (!roundOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Council round not found.";
            return res;
        }
        CouncilRoundRecord round = *roundOpt;
        if (round.phase != CouncilRoundPhase::CollectingCritiques)
        {
            res.errorCode = "ILLEGAL_STATE";
            res.messageEn = "Round is not in COLLECTING_CRITIQUES phase.";
            return res;
        }
        if (round.critiqueAssignments.size() != 6 || round.critiques.size() != 6)
        {
            res.errorCode = "PARTICIPATION_INCOMPLETE";
            res.messageEn = "All six directed critiques are required before rebuttal and revision.";
            return res;
        }
        for (auto const& a : round.critiqueAssignments)
        {
            if (!a.completed || a.critiqueId.empty())
            {
                res.errorCode = "PARTICIPATION_INCOMPLETE";
                res.messageEn = std::string("Missing mandatory directed critique slot ") + CritiqueSlotText(a.slot);
                return res;
            }
        }

        round.phase = CouncilRoundPhase::CollectingRebuttals;
        round.updatedAtUtc = UtcTimestampNow();

        std::string err;
        if (!repo_.SaveRound(round, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        res.ok = true;
        res.round = std::move(round);
        res.messageEn = "All six directed critiques verified; rebuttal phase opened.";
        return res;
    }

    RoundOperationResult CouncilEngine::SubmitRebuttal(
        std::string const& roundId,
        RebuttalInput const& input)
    {
        std::lock_guard lock(mutex_);
        RoundOperationResult res;
        auto roundOpt = repo_.GetRound(roundId);
        if (!roundOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Council round not found.";
            return res;
        }
        CouncilRoundRecord round = *roundOpt;
        if (round.phase != CouncilRoundPhase::CollectingRebuttals)
        {
            res.errorCode = "ILLEGAL_STATE";
            res.messageEn = "Round is not collecting rebuttals.";
            return res;
        }
        if (input.approvedEpoch != round.approvedEpoch || input.contextDigest != round.contextDigest)
        {
            res.errorCode = "EPOCH_MISMATCH";
            res.messageEn = "Rebuttal epoch or context digest does not match round.";
            return res;
        }
        if (!ValidateCouncilEnglishProse(input.rebuttalEn, input.allowedTechnicalTokens))
        {
            res.errorCode = "LANGUAGE_ADMISSION_BLOCKED";
            res.messageEn = "Rebuttal text failed fail-closed English prose gate.";
            return res;
        }

        CritiqueRecord const* targetCritique = nullptr;
        for (auto const& c : round.critiques)
        {
            if (c.critiqueId == input.targetCritiqueId) { targetCritique = &c; break; }
        }
        if (!targetCritique || targetCritique->targetCli != input.authorCli ||
            targetCritique->targetPositionId != input.targetPositionId)
        {
            res.errorCode = "SCHEMA_INVALID";
            res.messageEn = "Rebuttal must match an assigned critique targeting the author's frozen position.";
            return res;
        }

        RebuttalRecord reb;
        reb.rebuttalId = NewUuid();
        reb.roundId = round.roundId;
        reb.authorCli = input.authorCli;
        reb.targetCritiqueId = input.targetCritiqueId;
        reb.targetPositionId = input.targetPositionId;
        reb.rebuttalEn = input.rebuttalEn;
        reb.createdAtUtc = UtcTimestampNow();

        if (input.createRevision)
        {
            if (!ValidateCouncilEnglishProse(input.revisedRationaleEn, input.allowedTechnicalTokens))
            {
                res.errorCode = "LANGUAGE_ADMISSION_BLOCKED";
                res.messageEn = "Revised position rationale failed fail-closed English prose gate.";
                return res;
            }
            PositionRevision rev;
            rev.revisionId = NewUuid();
            rev.decisionPointId = round.decisionPointId;
            rev.roundId = round.roundId;
            rev.authorCli = input.authorCli;
            rev.predecessorPositionId = input.targetPositionId;
            rev.rebuttalId = reb.rebuttalId;
            rev.rationaleEn = input.revisedRationaleEn;
            rev.createdAtUtc = UtcTimestampNow();

            for (auto const& cIn : input.revisedClaims)
            {
                if (!cIn.statementEn.empty() &&
                    !ValidateCouncilEnglishProse(cIn.statementEn, input.allowedTechnicalTokens))
                {
                    res.errorCode = "LANGUAGE_ADMISSION_BLOCKED";
                    res.messageEn = "Revised claim statement failed fail-closed English prose gate.";
                    return res;
                }
                ClaimQualityRecord cq;
                cq.claimId = cIn.claimId.empty() ? NewUuid() : cIn.claimId;
                cq.positionId = rev.revisionId;
                cq.contextDigest = round.contextDigest;
                cq.classification = cIn.classification;
                cq.loadBearing = cIn.loadBearing;
                cq.evidenceState = cIn.evidenceState;
                cq.sourceIds = cIn.sourceIds;
                cq.premiseClaimIds = cIn.premiseClaimIds;
                cq.contradictingEvidenceIds = cIn.contradictingEvidenceIds;
                cq.authorityId = cIn.authorityId;
                cq.inferenceRule = cIn.inferenceRule;
                cq.adequacyNote = cIn.adequacyNote;
                cq.statementEn = cIn.statementEn;
                rev.claims.push_back(std::move(cq));
            }

            std::ostringstream ros;
            ros << "{"
                << "\"revision_id\":" << JsonQuote(rev.revisionId) << ","
                << "\"predecessor_position_id\":" << JsonQuote(rev.predecessorPositionId) << ","
                << "\"rebuttal_id\":" << JsonQuote(rev.rebuttalId) << ","
                << "\"rationale_en\":" << JsonQuote(rev.rationaleEn)
                << "}";
            auto const dig = ComputeJcsSha256(ros.str());
            if (!dig)
            {
                res.errorCode = "INTERNAL_ERROR";
                res.messageEn = "Failed to compute revision digest.";
                return res;
            }
            rev.revisionDigest = *dig;
            reb.successorRevisionId = rev.revisionId;
            round.revisions.push_back(std::move(rev));
        }

        round.rebuttals.push_back(std::move(reb));
        round.updatedAtUtc = UtcTimestampNow();

        std::string err;
        if (!repo_.SaveRound(round, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        res.ok = true;
        res.round = std::move(round);
        res.messageEn = "Rebuttal recorded.";
        return res;
    }

    RoundOperationResult CouncilEngine::CloseRebuttals(std::string const& roundId)
    {
        std::lock_guard lock(mutex_);
        RoundOperationResult res;
        auto roundOpt = repo_.GetRound(roundId);
        if (!roundOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Council round not found.";
            return res;
        }
        CouncilRoundRecord round = *roundOpt;
        if (round.phase != CouncilRoundPhase::CollectingRebuttals)
        {
            res.errorCode = "ILLEGAL_STATE";
            res.messageEn = "Round is not in COLLECTING_REBUTTALS phase.";
            return res;
        }

        // Every author that received a critique must have at least one recorded rebuttal.
        std::unordered_set<int> rebuttedAuthors;
        for (auto const& b : round.rebuttals) rebuttedAuthors.insert(static_cast<int>(b.authorCli));
        if (rebuttedAuthors.size() < 3)
        {
            res.errorCode = "PARTICIPATION_INCOMPLETE";
            res.messageEn = "All three participants must submit required rebuttals before closing rebuttals.";
            return res;
        }

        round.phase = CouncilRoundPhase::Synthesizing;
        round.updatedAtUtc = UtcTimestampNow();

        std::string err;
        if (!repo_.SaveRound(round, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        res.ok = true;
        res.round = std::move(round);
        res.messageEn = "Rebuttals complete; synthesis phase opened.";
        return res;
    }

    RoundOperationResult CouncilEngine::SubmitSynthesis(
        std::string const& roundId,
        SynthesisInput const& input,
        std::vector<EvidenceRecord> const& evidenceStore)
    {
        std::lock_guard lock(mutex_);
        RoundOperationResult res;
        auto roundOpt = repo_.GetRound(roundId);
        if (!roundOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Council round not found.";
            return res;
        }
        CouncilRoundRecord round = *roundOpt;
        if (round.phase != CouncilRoundPhase::Synthesizing &&
            round.phase != CouncilRoundPhase::AwaitingSynthesisReviews)
        {
            res.errorCode = "ILLEGAL_STATE";
            res.messageEn = "Round is not in a phase accepting synthesis.";
            return res;
        }
        if (input.chairCli != round.roles.chairProposer)
        {
            res.errorCode = "AUTHORITY_MISSING";
            res.messageEn = "Only the assigned rotating chair may submit a synthesis candidate.";
            return res;
        }
        if (input.approvedEpoch != round.approvedEpoch || input.contextDigest != round.contextDigest)
        {
            res.errorCode = "EPOCH_MISMATCH";
            res.messageEn = "Synthesis epoch or context digest does not match active round.";
            return res;
        }
        if (!ValidateCouncilEnglishProse(input.summaryEn, input.allowedTechnicalTokens) ||
            !ValidateCouncilEnglishProse(input.rationaleEn, input.allowedTechnicalTokens) ||
            !ValidateCouncilEnglishProse(input.proposedResolutionEn, input.allowedTechnicalTokens))
        {
            res.errorCode = "LANGUAGE_ADMISSION_BLOCKED";
            res.messageEn = "Synthesis prose failed fail-closed English prose gate.";
            return res;
        }

        // Must cite ALL surviving positions (cannot omit peers or merge only chair's position).
        std::unordered_set<std::string> citedPositions(
            input.survivingPositionIds.begin(), input.survivingPositionIds.end());
        for (auto const& p : round.proposals)
        {
            if (!citedPositions.count(p.positionId))
            {
                res.errorCode = "QUALITY_REFUSED";
                res.messageEn = "Synthesis must cite every surviving proposal position.";
                return res;
            }
        }

        // C11 6-slot Claim-to-Critique Coverage Matrix validation.
        if (input.coverageMatrix.size() != 6)
        {
            res.errorCode = "QUALITY_REFUSED";
            res.messageEn = "Synthesis requires exact 6-slot Claim-to-Critique Coverage Matrix.";
            return res;
        }

        std::array<bool, 6> slotsSeen{ false, false, false, false, false, false };
        for (auto const& cov : input.coverageMatrix)
        {
            int const sIdx = static_cast<int>(cov.slot);
            if (sIdx < 0 || sIdx >= 6 || slotsSeen[sIdx])
            {
                res.errorCode = "QUALITY_REFUSED";
                res.messageEn = "Duplicate or invalid slot in Claim-to-Critique Coverage Matrix.";
                return res;
            }
            slotsSeen[sIdx] = true;

            if (cov.checksSummaryEn.size() < 12 ||
                !ValidateCouncilEnglishProse(cov.checksSummaryEn, input.allowedTechnicalTokens))
            {
                res.errorCode = "QUALITY_REFUSED";
                res.messageEn = "Coverage row checks summary must be substantive English (>= 12 chars).";
                return res;
            }

            CritiqueRecord const* actualCritique = nullptr;
            for (auto const& c : round.critiques)
            {
                if (c.critiqueId == cov.critiqueId && c.slot == cov.slot)
                {
                    actualCritique = &c;
                    break;
                }
            }
            if (!actualCritique)
            {
                res.errorCode = "QUALITY_REFUSED";
                res.messageEn = "Coverage row does not match an actual directed critique in this round.";
                return res;
            }
            if (cov.targetPositionId != actualCritique->targetPositionId ||
                cov.contextDigest != round.contextDigest)
            {
                res.errorCode = "QUALITY_REFUSED";
                res.messageEn = "Coverage row target position or context digest mismatches frozen critique.";
                return res;
            }

            // Disposition-specific C11 proof checks (prevents CQ04 misquotation!)
            if (cov.disposition == CritiqueDisposition::ResolvedByRevision)
            {
                bool validRev = false;
                for (auto const& rev : round.revisions)
                {
                    if (rev.revisionId == cov.successorRevisionId &&
                        rev.predecessorPositionId == cov.targetPositionId)
                    {
                        validRev = true;
                        break;
                    }
                }
                if (!validRev)
                {
                    res.errorCode = "QUALITY_REFUSED";
                    res.messageEn = "RESOLVED_BY_REVISION requires a verified immutable successor revision in this round.";
                    return res;
                }
            }
            else if (cov.disposition == CritiqueDisposition::RefutedByEvidence)
            {
                bool hasSupportedEvidence = false;
                for (auto const& evId : cov.evidenceIds)
                {
                    for (auto const& ev : evidenceStore)
                    {
                        if (ev.evidenceId == evId && ev.state == EvidenceState::Supported)
                        {
                            hasSupportedEvidence = true;
                            break;
                        }
                    }
                    if (hasSupportedEvidence) break;
                }
                if (!hasSupportedEvidence)
                {
                    res.errorCode = "QUALITY_REFUSED";
                    res.messageEn = "REFUTED_BY_EVIDENCE requires supported independent evidence.";
                    return res;
                }
            }
            else if (cov.disposition == CritiqueDisposition::SurvivingTradeOff)
            {
                if (cov.tradeoffIds.empty())
                {
                    res.errorCode = "QUALITY_REFUSED";
                    res.messageEn = "SURVIVING_TRADE_OFF requires at least one tradeoff ID.";
                    return res;
                }
            }
            else if (cov.disposition == CritiqueDisposition::UnresolvedFact)
            {
                if (cov.factualQuestionId.empty())
                {
                    res.errorCode = "QUALITY_REFUSED";
                    res.messageEn = "UNRESOLVED_FACT requires a linked factual question ID.";
                    return res;
                }
            }
        }

        auto const covDigestOpt = ComputeCoverageDigest(input.coverageMatrix);
        if (!covDigestOpt)
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = "Failed to compute canonical coverage digest.";
            return res;
        }

        auto const matrix = BuildEvaluationMatrix(round);

        SynthesisRecord syn;
        syn.synthesisId = NewUuid();
        syn.decisionPointId = round.decisionPointId;
        syn.roundId = round.roundId;
        syn.chairCli = input.chairCli;
        syn.approvedEpoch = input.approvedEpoch;
        syn.contextDigest = input.contextDigest;
        syn.survivingPositionIds = input.survivingPositionIds;
        syn.summaryEn = input.summaryEn;
        syn.rationaleEn = input.rationaleEn;
        syn.proposedResolutionEn = input.proposedResolutionEn;
        syn.coverageMatrix = input.coverageMatrix;
        syn.sharedAssumptionChallengeIds = input.sharedAssumptionChallengeIds;
        syn.revisionNumber = round.synthesis.has_value() ? (round.synthesis->revisionNumber + 1) : 1;
        syn.coverageDigest = *covDigestOpt;
        syn.alternativeMatrixDigest = matrix.matrixDigest;
        syn.createdAtUtc = UtcTimestampNow();

        auto const synDigestOpt = ComputeSynthesisDigest(syn);
        if (!synDigestOpt)
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = "Failed to compute canonical synthesis digest.";
            return res;
        }
        syn.synthesisDigest = *synDigestOpt;

        // Changing synthesis or coverage invalidates both prior non-chair reviews (C02/C11).
        round.synthesis = std::move(syn);
        round.synthesisReviews.clear();
        round.phase = CouncilRoundPhase::AwaitingSynthesisReviews;
        round.updatedAtUtc = UtcTimestampNow();

        std::string err;
        if (!repo_.SaveRound(round, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        res.ok = true;
        res.round = std::move(round);
        res.messageEn = "Synthesis candidate submitted; awaiting exact-digest reviews from both non-chair peers.";
        return res;
    }

    RoundOperationResult CouncilEngine::SubmitSynthesisReview(
        std::string const& roundId,
        SynthesisReviewInput const& input)
    {
        std::lock_guard lock(mutex_);
        RoundOperationResult res;
        auto roundOpt = repo_.GetRound(roundId);
        if (!roundOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Council round not found.";
            return res;
        }
        CouncilRoundRecord round = *roundOpt;
        if (round.phase != CouncilRoundPhase::AwaitingSynthesisReviews || !round.synthesis.has_value())
        {
            res.errorCode = "ILLEGAL_STATE";
            res.messageEn = "Round is not awaiting synthesis reviews.";
            return res;
        }
        if (input.origin != SubmissionOrigin::CouncilChannel)
        {
            res.errorCode = "CONVERSATIONAL_SUBSTITUTE_FORBIDDEN";
            res.messageEn = "Conversational peer reviews cannot satisfy FULL council synthesis reviews.";
            return res;
        }
        if (input.reviewerCli == round.roles.chairProposer)
        {
            res.errorCode = "AUTHORITY_MISSING";
            res.messageEn = "Round chair cannot review or certify its own synthesis.";
            return res;
        }
        if (input.approvedEpoch != round.approvedEpoch || input.contextDigest != round.contextDigest)
        {
            res.errorCode = "EPOCH_MISMATCH";
            res.messageEn = "Synthesis review epoch or context digest is stale.";
            return res;
        }
        if (input.synthesisId != round.synthesis->synthesisId ||
            input.synthesisDigest != round.synthesis->synthesisDigest ||
            input.coverageDigest != round.synthesis->coverageDigest)
        {
            res.errorCode = "STALE_REVIEW_REFUSED";
            res.messageEn = "Synthesis review digest or coverage digest does not match current synthesis revision.";
            return res;
        }
        if (!input.notesEn.empty() && !ValidateCouncilEnglishProse(input.notesEn, input.allowedTechnicalTokens))
        {
            res.errorCode = "LANGUAGE_ADMISSION_BLOCKED";
            res.messageEn = "Synthesis review notes failed fail-closed English prose gate.";
            return res;
        }

        for (auto const& existing : round.synthesisReviews)
        {
            if (existing.reviewerCli == input.reviewerCli &&
                existing.synthesisDigest == input.synthesisDigest &&
                existing.coverageDigest == input.coverageDigest)
            {
                res.errorCode = "DUPLICATE_IDENTICAL";
                res.messageEn = "Non-chair reviewer already submitted review for this exact synthesis digest.";
                return res;
            }
        }

        SynthesisReviewProof proof;
        proof.reviewId = NewUuid();
        proof.reviewerCli = input.reviewerCli;
        proof.synthesisId = input.synthesisId;
        proof.synthesisDigest = input.synthesisDigest;
        proof.coverageDigest = input.coverageDigest;
        proof.disposition = input.disposition;
        proof.notesEn = input.notesEn;
        proof.createdAtUtc = UtcTimestampNow();

        round.synthesisReviews.push_back(std::move(proof));
        round.updatedAtUtc = UtcTimestampNow();

        std::string err;
        if (!repo_.SaveRound(round, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        res.ok = true;
        res.round = std::move(round);
        res.messageEn = "Exact-digest non-chair synthesis review recorded.";
        return res;
    }

    RoundSealResult CouncilEngine::SealCouncilRound(
        std::string const& roundId,
        RoundSealEvaluationInput const& evalInput)
    {
        std::lock_guard lock(mutex_);
        RoundSealResult res;

        auto roundOpt = repo_.GetRound(roundId);
        if (!roundOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Council round not found.";
            return res;
        }
        CouncilRoundRecord round = *roundOpt;
        auto pointOpt = repo_.GetDecisionPoint(round.decisionPointId);
        if (!pointOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Owning decision point not found.";
            return res;
        }
        DecisionPointRecord point = *pointOpt;

        auto persistBlockedOrPaused = [&](CouncilRoundPhase targetPhase, QualityGateOutcome gate, std::string const& code, std::string const& msg) {
            round.phase = targetPhase;
            round.blockedReasonEn = msg;
            round.updatedAtUtc = UtcTimestampNow();
            std::string err;
            repo_.SaveRound(round, err);
            res.sealed = false;
            res.ok = true;
            res.phase = targetPhase;
            res.externalOutcome = ExternalRoundOutcome::None;
            res.qualityGate = gate;
            res.errorCode = code;
            res.messageEn = msg;
        };

        // ------------------------------------------------------------------
        // D-03 Priority 1: Explicit authorized emergency Pause / Stop
        // ------------------------------------------------------------------
        if (evalInput.emergencyStopActive)
        {
            persistBlockedOrPaused(CouncilRoundPhase::Blocked, QualityGateOutcome::Blocked,
                "EMERGENCY_STOP", "D-03 Priority 1: Emergency Stop executed immediately; progress preserved.");
            return res;
        }
        if (evalInput.emergencyPauseActive)
        {
            persistBlockedOrPaused(CouncilRoundPhase::Paused, QualityGateOutcome::Blocked,
                "EMERGENCY_PAUSE", "D-03 Priority 1: Emergency Pause executed immediately; progress preserved.");
            return res;
        }

        // ------------------------------------------------------------------
        // D-03 Priority 2: Invalid authority, stale epoch, unsafe effect, policy failure, prior HARD_LOCK conflict
        // ------------------------------------------------------------------
        if (!evalInput.authorityValid || evalInput.unsafePhysicalEffect ||
            evalInput.policyFailed || evalInput.priorHardLockConflict)
        {
            QualityGateOutcome const gate = evalInput.priorHardLockConflict
                ? QualityGateOutcome::HoldAuthority
                : QualityGateOutcome::Blocked;
            persistBlockedOrPaused(CouncilRoundPhase::Blocked, gate,
                evalInput.priorHardLockConflict ? "HOLD_AUTHORITY" : "AUTHORITY_OR_POLICY_BLOCKED",
                "D-03 Priority 2: Authority, epoch, safety, policy, or prior hard-lock check failed.");
            return res;
        }

        // ------------------------------------------------------------------
        // D-03 Priority 3: Incomplete mandatory participation
        // (proposals < 3, critiques < 6, missing rebuttals, or missing/stale non-chair synthesis review)
        // ------------------------------------------------------------------
        std::vector<std::string> missing;
        if (round.proposals.size() != 3) missing.push_back("MISSING_PROPOSALS");
        if (round.critiques.size() != 6) missing.push_back("MISSING_DIRECTED_CRITIQUES");
        for (auto const& a : round.critiqueAssignments)
        {
            if (!a.completed) missing.push_back(std::string("CRITIQUE_SLOT_") + CritiqueSlotText(a.slot));
        }
        {
            std::unordered_set<int> rebAuthors;
            for (auto const& b : round.rebuttals) rebAuthors.insert(static_cast<int>(b.authorCli));
            if (rebAuthors.size() < 3) missing.push_back("MISSING_REBUTTALS");
        }
        bool synthesisAcceptedByBothPeers = false;
        bool synthesisRevisionRequested = false;
        bool synthesisBlockedByPeer = false;
        if (round.synthesis.has_value())
        {
            int matchingReviews = 0;
            int acceptReviews = 0;
            std::unordered_set<int> nonChairReviewers;
            for (auto const& rv : round.synthesisReviews)
            {
                if (rv.reviewerCli != round.roles.chairProposer &&
                    rv.synthesisId == round.synthesis->synthesisId &&
                    rv.synthesisDigest == round.synthesis->synthesisDigest &&
                    rv.coverageDigest == round.synthesis->coverageDigest)
                {
                    if (nonChairReviewers.insert(static_cast<int>(rv.reviewerCli)).second)
                    {
                        ++matchingReviews;
                        if (rv.disposition == SynthesisReviewDisposition::Accept) ++acceptReviews;
                        else if (rv.disposition == SynthesisReviewDisposition::RequestRevision) synthesisRevisionRequested = true;
                        else if (rv.disposition == SynthesisReviewDisposition::Block) synthesisBlockedByPeer = true;
                    }
                }
            }
            if (matchingReviews < 2)
            {
                missing.push_back("MISSING_EXACT_DIGEST_SYNTHESIS_REVIEW");
            }
            else if (acceptReviews == 2)
            {
                synthesisAcceptedByBothPeers = true;
            }
        }

        if (!missing.empty())
        {
            res.missingObligations = missing;
            persistBlockedOrPaused(CouncilRoundPhase::Blocked, QualityGateOutcome::ParticipationIncomplete,
                "PARTICIPATION_INCOMPLETE",
                "D-03 Priority 3: Mandatory FULL participation incomplete; cannot convert to cap reached or positive verdict.");
            return res;
        }

        // Compute comparable position digest & evaluation matrix
        round.comparablePositionDigest = ComputeComparablePositionDigest(round.proposals, round.revisions)
            .value_or(std::string{});
        auto const evalMatrix = BuildEvaluationMatrix(round);
        res.evaluationMatrix = evalMatrix;

        // Collect all evidence IDs, option IDs, unresolved facts, trade-offs, and conflicts
        std::vector<std::string> allEvidenceIds;
        std::vector<std::string> allClaimIds;
        std::vector<std::string> allPositionIds;
        std::vector<std::string> optionIds;
        std::vector<std::string> unresolvedFacts = evalInput.unresolvedFactIds;
        std::vector<std::string> tradeoffIds = evalInput.userTradeoffOptionIds;
        std::vector<std::string> unresolvedChallenges;

        for (auto const& p : round.proposals)
        {
            allPositionIds.push_back(p.positionId);
            if (!p.proposedOptionId.empty()) optionIds.push_back(p.proposedOptionId);
            for (auto const& c : p.claims)
            {
                allClaimIds.push_back(c.claimId);
                for (auto const& evId : c.sourceIds) allEvidenceIds.push_back(evId);
            }
        }
        if (round.synthesis.has_value())
        {
            for (auto const& cov : round.synthesis->coverageMatrix)
            {
                if (cov.disposition == CritiqueDisposition::UnresolvedFact && !cov.factualQuestionId.empty())
                {
                    unresolvedFacts.push_back(cov.factualQuestionId);
                }
                else if (cov.disposition == CritiqueDisposition::SurvivingTradeOff)
                {
                    tradeoffIds.insert(tradeoffIds.end(), cov.tradeoffIds.begin(), cov.tradeoffIds.end());
                }
                else if (cov.disposition == CritiqueDisposition::UnresolvedChallenge)
                {
                    unresolvedChallenges.push_back(cov.critiqueId);
                }
            }
        }

        // ------------------------------------------------------------------
        // D-03 Priority 4: Completed round with unresolved factual question
        // (Fact strictly precedes user preference/choice!)
        // ------------------------------------------------------------------
        if (!unresolvedFacts.empty())
        {
            round.phase = CouncilRoundPhase::Complete;
            round.externalOutcome = ExternalRoundOutcome::SealedWithOpenQuestion;
            round.updatedAtUtc = UtcTimestampNow();
            point.terminal = false; // Resumable with next numbered round after user answers
            point.terminalOutcome = ExternalRoundOutcome::SealedWithOpenQuestion;

            std::string err;
            repo_.SaveRound(round, err);
            repo_.SaveDecisionPoint(point, err);

            ChoiceExplanationPacket cp;
            cp.decisionPointId = point.decisionPointId;
            cp.packetKind = "OPEN_FACT";
            cp.questionEn = point.questionEn;
            cp.optionIds = optionIds;
            cp.sourceEvidenceIds = allEvidenceIds;
            cp.unresolvedFactIds = unresolvedFacts;
            cp.scopeDigest = round.contextDigest;
            cp.nextActionEn = "Provide missing factual answer via persisted UserContribution.";

            res.sealed = true;
            res.ok = true;
            res.phase = CouncilRoundPhase::Complete;
            res.externalOutcome = ExternalRoundOutcome::SealedWithOpenQuestion;
            res.qualityGate = QualityGateOutcome::D03OpenFact;
            res.choicePacket = std::move(cp);
            res.messageEn = "D-03 Priority 4: Sealed with an open factual question.";
            return res;
        }

        // ------------------------------------------------------------------
        // D-03 Priority 5: Completed round with unresolved user preference/choice/trade-off
        // ------------------------------------------------------------------
        if (!tradeoffIds.empty() || synthesisBlockedByPeer)
        {
            round.phase = CouncilRoundPhase::Complete;
            round.externalOutcome = ExternalRoundOutcome::Escalated;
            round.updatedAtUtc = UtcTimestampNow();
            point.terminal = false;
            point.terminalOutcome = ExternalRoundOutcome::Escalated;

            std::string err;
            repo_.SaveRound(round, err);
            repo_.SaveDecisionPoint(point, err);

            auto pkt = BuildEscalationPacket(point, round, optionIds, tradeoffIds, allEvidenceIds);
            res.sealed = true;
            res.ok = true;
            res.phase = CouncilRoundPhase::Complete;
            res.externalOutcome = ExternalRoundOutcome::Escalated;
            res.qualityGate = QualityGateOutcome::D03Escalated;
            res.choicePacket = pkt.choicePacket;
            res.escalationPacket = std::move(pkt);
            res.messageEn = "D-03 Priority 5: Escalated with conflict matrix and choice packet.";
            return res;
        }

        // ------------------------------------------------------------------
        // D-03 Priority 6: Insufficient evidence or unsupported load-bearing claim
        // (Includes CQ06/CQ07/CQ08/CQ09 checks: deduplicates observations!)
        // ------------------------------------------------------------------
        bool evidenceOk = true;
        std::string evidenceFailureReason;
        std::unordered_map<std::string, ClaimQualityRecord> claimById;
        std::vector<ClaimQualityRecord> gradedClaims;
        for (auto const& p : round.proposals)
        {
            // If position was revised in this round, grade the revised claims!
            std::vector<ClaimQualityRecord> const* activeClaims = &p.claims;
            for (auto const& rev : round.revisions)
            {
                if (rev.predecessorPositionId == p.positionId) activeClaims = &rev.claims;
            }
            for (auto c : *activeClaims)
            {
                ClaimInput ci;
                ci.claimId = c.claimId;
                ci.classification = c.classification;
                ci.loadBearing = c.loadBearing;
                ci.evidenceState = c.evidenceState;
                ci.sourceIds = c.sourceIds;
                ci.premiseClaimIds = c.premiseClaimIds;
                ci.contradictingEvidenceIds = c.contradictingEvidenceIds;
                ci.authorityId = c.authorityId;
                ci.inferenceRule = c.inferenceRule;
                c.computedGrade = GradeClaim(ci, evalInput.evidenceStore);
                claimById[c.claimId] = c;
                gradedClaims.push_back(c);
            }
        }

        for (auto const& c : gradedClaims)
        {
            if (!c.loadBearing) continue;

            if (!c.contradictingEvidenceIds.empty() || c.evidenceState == EvidenceState::Contradicted)
            {
                evidenceOk = false;
                evidenceFailureReason = "Contradicted load-bearing claim (" + c.claimId + ") overrides agent agreement.";
                break;
            }
            if (c.evidenceState == EvidenceState::Inconclusive || c.evidenceState == EvidenceState::Stale)
            {
                evidenceOk = false;
                evidenceFailureReason = "Load-bearing claim (" + c.claimId + ") has inconclusive or stale evidence.";
                break;
            }
            if (c.classification == ClaimClassification::Assumption ||
                c.computedGrade == ComputedEvidenceGrade::Assumption)
            {
                evidenceOk = false;
                evidenceFailureReason = "Load-bearing claim (" + c.claimId + ") rests on an unverified assumption.";
                break;
            }
            if (c.classification == ClaimClassification::LogicalInference)
            {
                if (c.inferenceRule.size() < 8 || c.premiseClaimIds.empty())
                {
                    evidenceOk = false;
                    evidenceFailureReason = "Logical inference claim lacks explicit rule or premises.";
                    break;
                }
                for (auto const& pid : c.premiseClaimIds)
                {
                    auto pit = claimById.find(pid);
                    if (pit == claimById.end() ||
                        pit->second.computedGrade == ComputedEvidenceGrade::Assumption ||
                        pit->second.evidenceState != EvidenceState::Supported)
                    {
                        evidenceOk = false;
                        evidenceFailureReason = "Logical inference relies on an unverified premise (" + pid + ").";
                        break;
                    }
                }
                if (!evidenceOk) break;
            }
            if (c.classification == ClaimClassification::EmpiricalObservation)
            {
                // Deduplicate distinct underlying observations (CQ08)
                std::unordered_set<std::string> distinctObservations;
                for (auto const& srcId : c.sourceIds)
                {
                    for (auto const& ev : evalInput.evidenceStore)
                    {
                        if (ev.evidenceId == srcId && ev.state == EvidenceState::Supported)
                        {
                            distinctObservations.insert(
                                ev.observationIdentity.empty() ? ev.evidenceId : ev.observationIdentity);
                        }
                    }
                }
                if (distinctObservations.empty())
                {
                    evidenceOk = false;
                    evidenceFailureReason = "Empirical observation claim lacks supported reproducible observation.";
                    break;
                }
            }
        }

        if (!evidenceOk)
        {
            persistBlockedOrPaused(CouncilRoundPhase::Blocked, QualityGateOutcome::EvidenceBlocked,
                "EVIDENCE_INADEQUATE",
                "D-03 Priority 6: " + evidenceFailureReason);
            return res;
        }

        // Check unresolved challenges from coverage matrix or rebuttals
        bool const hasUnresolvedChallenges = !unresolvedChallenges.empty() || synthesisRevisionRequested;

        // ------------------------------------------------------------------
        // D-03 Priority 7: Eligible reviewed synthesis
        // ------------------------------------------------------------------
        if (round.synthesis.has_value() && synthesisAcceptedByBothPeers && !hasUnresolvedChallenges)
        {
            round.phase = CouncilRoundPhase::Complete;
            round.externalOutcome = ExternalRoundOutcome::Synthesized;
            round.updatedAtUtc = UtcTimestampNow();
            point.terminal = true;
            point.terminalOutcome = ExternalRoundOutcome::Synthesized;

            std::string err;
            repo_.SaveRound(round, err);
            repo_.SaveDecisionPoint(point, err);

            SynthesisQualityPacket qp;
            qp.decisionPointId = point.decisionPointId;
            qp.roundId = round.roundId;
            qp.contextDigest = round.contextDigest;
            qp.synthesisDigest = round.synthesis->synthesisDigest;
            qp.coverageDigest = round.synthesis->coverageDigest;
            qp.frozenProposalDigest = round.frozenProposalDigest;
            qp.survivingPositionIds = round.synthesis->survivingPositionIds;
            qp.claimQuality = gradedClaims;
            qp.critiqueCoverage = round.synthesis->coverageMatrix;
            qp.synthesisReviews = round.synthesisReviews;
            qp.sharedAssumptionChallenges = round.synthesis->sharedAssumptionChallengeIds;
            qp.alternativeMatrixDigest = evalMatrix.matrixDigest;
            qp.evidenceAdequacy = "PASS";
            qp.conflictCoverage = "PASS";
            qp.authorityConsistency = "PASS";

            decisions::CandidateDecisionOutcome cand;
            cand.decisionPointId = point.decisionPointId;
            cand.roundId = round.roundId;
            cand.projectId = point.projectId;
            cand.approvedEpoch = round.approvedEpoch;
            cand.contextDigest = round.contextDigest;
            cand.externalOutcome = "SYNTHESIZED";
            cand.question = point.questionEn;
            cand.chosenResolution = round.synthesis->proposedResolutionEn;
            cand.rationale = round.synthesis->rationaleEn;
            cand.optionIds = optionIds;
            cand.positionIds = allPositionIds;
            cand.claimIds = allClaimIds;
            cand.evidenceIds = allEvidenceIds;
            cand.synthesisId = round.synthesis->synthesisId;
            cand.synthesisDigest = round.synthesis->synthesisDigest;
            cand.alternativeMatrixDigest = evalMatrix.matrixDigest;
            cand.affectedRequirementIds = point.affectedAuthorityIds;
            cand.allPositiveGatesPassed = true;
            cand.evidenceAdequate = true;

            res.sealed = true;
            res.ok = true;
            res.phase = CouncilRoundPhase::Complete;
            res.externalOutcome = ExternalRoundOutcome::Synthesized;
            res.qualityGate = QualityGateOutcome::EligibleSynthesis;
            res.qualityPacket = std::move(qp);
            res.candidateOutcome = std::move(cand);
            res.messageEn = "D-03 Priority 7: Synthesized candidate outcome emitted (requires RequirementDecisionService binding).";
            return res;
        }

        // ------------------------------------------------------------------
        // D-03 Priority 8: Two consecutive comparable complete rounds with identical
        // normalized surviving-position digests and all positive gates passed
        // ------------------------------------------------------------------
        bool comparableWithPrevious = false;
        if (!hasUnresolvedChallenges && round.roundNumber >= 2)
        {
            auto const allRounds = repo_.ListRoundsForPoint(point.decisionPointId);
            for (auto const& prev : allRounds)
            {
                if (prev.roundNumber + 1 == round.roundNumber &&
                    prev.phase == CouncilRoundPhase::Complete &&
                    prev.contextDigest == round.contextDigest &&
                    prev.approvedEpoch == round.approvedEpoch &&
                    !prev.comparablePositionDigest.empty() &&
                    prev.comparablePositionDigest == round.comparablePositionDigest)
                {
                    comparableWithPrevious = true;
                    break;
                }
            }
        }

        if (comparableWithPrevious)
        {
            round.phase = CouncilRoundPhase::Complete;
            round.externalOutcome = ExternalRoundOutcome::Converged;
            round.updatedAtUtc = UtcTimestampNow();
            point.terminal = true;
            point.terminalOutcome = ExternalRoundOutcome::Converged;

            std::string err;
            repo_.SaveRound(round, err);
            repo_.SaveDecisionPoint(point, err);

            decisions::CandidateDecisionOutcome cand;
            cand.decisionPointId = point.decisionPointId;
            cand.roundId = round.roundId;
            cand.projectId = point.projectId;
            cand.approvedEpoch = round.approvedEpoch;
            cand.contextDigest = round.contextDigest;
            cand.externalOutcome = "CONVERGED";
            cand.question = point.questionEn;
            cand.chosenResolution = round.proposals.empty() ? "" : round.proposals.front().rationaleEn;
            cand.rationale = "Two consecutive comparable FULL council rounds converged on identical normalized positions.";
            cand.optionIds = optionIds;
            cand.positionIds = allPositionIds;
            cand.claimIds = allClaimIds;
            cand.evidenceIds = allEvidenceIds;
            cand.alternativeMatrixDigest = evalMatrix.matrixDigest;
            cand.affectedRequirementIds = point.affectedAuthorityIds;
            cand.allPositiveGatesPassed = true;
            cand.evidenceAdequate = true;

            res.sealed = true;
            res.ok = true;
            res.phase = CouncilRoundPhase::Complete;
            res.externalOutcome = ExternalRoundOutcome::Converged;
            res.qualityGate = QualityGateOutcome::EligibleConvergence;
            res.candidateOutcome = std::move(cand);
            res.messageEn = "D-03 Priority 8: Converged across two consecutive comparable FULL rounds.";
            return res;
        }

        // ------------------------------------------------------------------
        // D-03 Priority 9: Completed unresolved round at 5-round cap
        // ------------------------------------------------------------------
        if (round.roundNumber >= kMaxRoundsPerDecisionPoint)
        {
            round.phase = CouncilRoundPhase::Complete;
            round.externalOutcome = ExternalRoundOutcome::CapReached;
            round.updatedAtUtc = UtcTimestampNow();
            point.terminal = true;
            point.terminalOutcome = ExternalRoundOutcome::CapReached;

            std::string err;
            repo_.SaveRound(round, err);
            repo_.SaveDecisionPoint(point, err);

            ChoiceExplanationPacket cp;
            cp.decisionPointId = point.decisionPointId;
            cp.packetKind = "CAP_REACHED_EXPLANATION";
            cp.questionEn = point.questionEn;
            cp.optionIds = optionIds;
            cp.sourceEvidenceIds = allEvidenceIds;
            cp.scopeDigest = round.contextDigest;
            cp.nextActionEn = "Authorize a successor decision point or reopen with explicit scope.";

            res.sealed = true;
            res.ok = true;
            res.phase = CouncilRoundPhase::Complete;
            res.externalOutcome = ExternalRoundOutcome::CapReached;
            res.qualityGate = QualityGateOutcome::CapReached;
            res.choicePacket = std::move(cp);
            res.messageEn = "D-03 Priority 9: Five-round decision-point cap reached.";
            return res;
        }

        // ------------------------------------------------------------------
        // D-03 Priority 10: Internal CONTINUE with registered cause and remaining budget
        // ------------------------------------------------------------------
        ContinueCause cause = ContinueCause::None;
        if (hasUnresolvedChallenges)
        {
            cause = ContinueCause::MaterialConflictRequiresReview;
        }
        else if (!round.revisions.empty())
        {
            cause = ContinueCause::PositionSetChanged;
        }
        else if (!round.synthesis.has_value())
        {
            cause = ContinueCause::ConvergenceConfirmationPending;
        }

        if (cause == ContinueCause::None)
        {
            persistBlockedOrPaused(CouncilRoundPhase::Blocked, QualityGateOutcome::Blocked,
                "NO_CONTINUE_CAUSE",
                "D-03 Priority 10 fallback: No permitted continuation cause; blocked without spinning.");
            return res;
        }

        round.phase = CouncilRoundPhase::Complete;
        round.externalOutcome = ExternalRoundOutcome::None;
        round.continueCause = cause;
        round.updatedAtUtc = UtcTimestampNow();

        // Open next numbered FULL round (r + 1) on the same decision point and ordinal `d`
        std::uint32_t const nextRoundNum = round.roundNumber + 1;
        CouncilRoundRecord nextRound;
        nextRound.roundId = NewUuid();
        nextRound.decisionPointId = point.decisionPointId;
        nextRound.projectId = point.projectId;
        nextRound.projectPointOrdinal = point.projectPointOrdinal;
        nextRound.roundNumber = nextRoundNum;
        nextRound.approvedEpoch = round.approvedEpoch;
        nextRound.contextDigest = round.contextDigest;
        nextRound.baselineContextDigest = round.baselineContextDigest;
        nextRound.roles = ComputeRoles(point.projectPointOrdinal, nextRoundNum);
        nextRound.phase = CouncilRoundPhase::Allocated;
        nextRound.createdAtUtc = UtcTimestampNow();
        nextRound.updatedAtUtc = nextRound.createdAtUtc;

        point.currentRoundNumber = nextRoundNum;
        point.roundIds.push_back(nextRound.roundId);

        std::string err;
        repo_.SaveRound(round, err);
        repo_.SaveRound(nextRound, err);
        repo_.SaveDecisionPoint(point, err);

        res.sealed = true;
        res.ok = true;
        res.phase = CouncilRoundPhase::Complete;
        res.externalOutcome = ExternalRoundOutcome::None;
        res.continueCause = cause;
        res.qualityGate = QualityGateOutcome::D03Continue;
        res.nextRoundOpened = true;
        res.nextRoundId = nextRound.roundId;
        res.messageEn = std::string("D-03 Priority 10: Sealed CONTINUE (") + ContinueCauseText(cause) + ").";
        return res;
    }

    RoundOperationResult CouncilEngine::RebaselinePointForMaterialChange(
        std::string const& decisionPointId,
        std::uint64_t newApprovedEpoch,
        std::string const& newContextDigest)
    {
        std::lock_guard lock(mutex_);
        RoundOperationResult res;
        auto pointOpt = repo_.GetDecisionPoint(decisionPointId);
        if (!pointOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Decision point not found.";
            return res;
        }
        DecisionPointRecord point = *pointOpt;
        if (point.currentRoundNumber >= kMaxRoundsPerDecisionPoint)
        {
            res.errorCode = "CAP_REACHED";
            res.messageEn = "Decision point round cap exhausted; rebaseline cannot reset five-round budget.";
            return res;
        }

        std::uint32_t const nextNum = point.currentRoundNumber + 1;
        CouncilRoundRecord nextRound;
        nextRound.roundId = NewUuid();
        nextRound.decisionPointId = point.decisionPointId;
        nextRound.projectId = point.projectId;
        nextRound.projectPointOrdinal = point.projectPointOrdinal;
        nextRound.roundNumber = nextNum;
        nextRound.approvedEpoch = newApprovedEpoch;
        nextRound.contextDigest = newContextDigest;
        nextRound.baselineContextDigest = newContextDigest; // New baseline forces fresh blind proposals
        nextRound.roles = ComputeRoles(point.projectPointOrdinal, nextNum);
        nextRound.phase = CouncilRoundPhase::Allocated;
        nextRound.createdAtUtc = UtcTimestampNow();
        nextRound.updatedAtUtc = nextRound.createdAtUtc;

        point.approvedEpoch = newApprovedEpoch;
        point.contextDigest = newContextDigest;
        point.currentRoundNumber = nextNum;
        point.roundIds.push_back(nextRound.roundId);

        std::string err;
        if (!repo_.SaveRound(nextRound, err) || !repo_.SaveDecisionPoint(point, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }

        res.ok = true;
        res.round = std::move(nextRound);
        res.messageEn = "Rebaselined decision point on new context without resetting five-round cap.";
        return res;
    }

    RoundOperationResult CouncilEngine::PauseRound(std::string const& roundId, std::string const& reasonEn)
    {
        std::lock_guard lock(mutex_);
        RoundOperationResult res;
        auto roundOpt = repo_.GetRound(roundId);
        if (!roundOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Council round not found.";
            return res;
        }
        CouncilRoundRecord round = *roundOpt;
        if (round.phase == CouncilRoundPhase::Complete)
        {
            res.errorCode = "ILLEGAL_STATE";
            res.messageEn = "Completed round cannot be paused.";
            return res;
        }
        round.phase = CouncilRoundPhase::Paused;
        round.blockedReasonEn = reasonEn;
        round.updatedAtUtc = UtcTimestampNow();

        std::string err;
        if (!repo_.SaveRound(round, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        res.ok = true;
        res.round = std::move(round);
        res.messageEn = "Council round paused.";
        return res;
    }

    RoundOperationResult CouncilEngine::ResumeRound(std::string const& roundId)
    {
        std::lock_guard lock(mutex_);
        RoundOperationResult res;
        auto roundOpt = repo_.GetRound(roundId);
        if (!roundOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Council round not found.";
            return res;
        }
        CouncilRoundRecord round = *roundOpt;
        if (round.phase != CouncilRoundPhase::Paused)
        {
            res.errorCode = "ILLEGAL_STATE";
            res.messageEn = "Only paused rounds can be resumed.";
            return res;
        }

        // Resume at earliest incomplete phase per C08
        if (round.proposals.size() < 3) round.phase = CouncilRoundPhase::CollectingProposals;
        else if (!round.proposalsDisclosed) round.phase = CouncilRoundPhase::ProposalsFrozen;
        else if (round.critiques.size() < 6) round.phase = CouncilRoundPhase::CollectingCritiques;
        else if (round.rebuttals.size() < 3) round.phase = CouncilRoundPhase::CollectingRebuttals;
        else if (!round.synthesis.has_value()) round.phase = CouncilRoundPhase::Synthesizing;
        else round.phase = CouncilRoundPhase::AwaitingSynthesisReviews;

        round.blockedReasonEn.clear();
        round.updatedAtUtc = UtcTimestampNow();

        std::string err;
        if (!repo_.SaveRound(round, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        res.ok = true;
        res.round = std::move(round);
        res.messageEn = "Council round resumed at earliest incomplete phase.";
        return res;
    }

    std::optional<DecisionPointRecord> CouncilEngine::GetDecisionPoint(std::string const& decisionPointId) const
    {
        return repo_.GetDecisionPoint(decisionPointId);
    }

    std::optional<CouncilRoundRecord> CouncilEngine::GetRound(std::string const& roundId) const
    {
        return repo_.GetRound(roundId);
    }

    std::vector<CouncilRoundRecord> CouncilEngine::ListRoundsForPoint(std::string const& decisionPointId) const
    {
        return repo_.ListRoundsForPoint(decisionPointId);
    }
}
