#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS 1
#endif
#include "PlanSyncService.h"
#include "Storage.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <sstream>
#include <unordered_set>

namespace mayasaba::plansync
{
    using decisions::ComputeJcsSha256;
    using decisions::JsonQuote;
    using decisions::UtcTimestampNow;

    namespace
    {
        std::size_t CliIndex(gateway::Cli cli) noexcept
        {
            return static_cast<std::size_t>(cli);
        }

        gateway::Cli CliAtIndex(std::size_t idx) noexcept
        {
            switch (idx % 3)
            {
            case 0: return gateway::Cli::Hermes;
            case 1: return gateway::Cli::KiloCode;
            default: return gateway::Cli::ClaudeCode;
            }
        }

        std::string NormalizeQuestionKey(std::string_view q)
        {
            std::string out;
            out.reserve(q.size());
            bool prevSpace = true;
            for (unsigned char ch : q)
            {
                if (std::isspace(ch))
                {
                    if (!prevSpace) { out.push_back(' '); prevSpace = true; }
                }
                else
                {
                    out.push_back(static_cast<char>(std::tolower(ch)));
                    prevSpace = false;
                }
            }
            while (!out.empty() && out.back() == ' ') out.pop_back();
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
                    else out.push_back(s[i]);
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

        std::string SerializeRequest(EngineeringRequestRecord const& r)
        {
            std::ostringstream os;
            os << "{"
               << "\"requestId\":" << JsonQuote(r.requestId) << ","
               << "\"projectId\":" << JsonQuote(r.projectId) << ","
               << "\"contributionId\":" << JsonQuote(r.contributionId) << ","
               << "\"submissionId\":" << JsonQuote(r.submissionId) << ","
               << "\"operationId\":" << JsonQuote(r.operationId) << ","
               << "\"idempotencyKey\":" << JsonQuote(r.idempotencyKey) << ","
               << "\"approvedEpoch\":" << r.approvedEpoch << ","
               << "\"currentStep\":" << static_cast<int>(r.currentStep) << ","
               << "\"intakeDisclosed\":" << (r.intakeDisclosed ? "true" : "false") << ","
               << "\"workRequestId\":" << JsonQuote(r.workRequestId) << ","
               << "\"activeBarrierId\":" << JsonQuote(r.activeBarrierId) << ","
               << "\"blockedReasonEn\":" << JsonQuote(r.blockedReasonEn) << ","
               << "\"createdAtUtc\":" << JsonQuote(r.createdAtUtc) << ","
               << "\"updatedAtUtc\":" << JsonQuote(r.updatedAtUtc) << ","
               << "\"assignedSessionIds\":[" << JsonQuote(r.assignedSessionIds[0]) << ","
               << JsonQuote(r.assignedSessionIds[1]) << "," << JsonQuote(r.assignedSessionIds[2]) << "],"
               << "\"councilDecisionPointIds\":" << SerializeStringArray(r.councilDecisionPointIds) << ","
               << "\"requestContext\":{"
               <<   "\"snapshotId\":" << JsonQuote(r.requestContext.snapshotId) << ","
               <<   "\"requestId\":" << JsonQuote(r.requestContext.requestId) << ","
               <<   "\"projectId\":" << JsonQuote(r.requestContext.projectId) << ","
               <<   "\"approvedEpoch\":" << r.requestContext.approvedEpoch << ","
               <<   "\"requestText\":" << JsonQuote(r.requestContext.requestText) << ","
               <<   "\"attachmentDigests\":" << SerializeStringArray(r.requestContext.attachmentDigests) << ","
               <<   "\"contextDigest\":" << JsonQuote(r.requestContext.contextDigest) << ","
               <<   "\"createdAtUtc\":" << JsonQuote(r.requestContext.createdAtUtc)
               << "},";

            os << "\"intakes\":[";
            for (std::size_t i = 0; i < r.intakes.size(); ++i)
            {
                auto const& itk = r.intakes[i];
                if (i > 0) os << ",";
                os << "{"
                   << "\"intakeId\":" << JsonQuote(itk.intakeId) << ","
                   << "\"cli\":" << static_cast<int>(itk.cli) << ","
                   << "\"sessionId\":" << JsonQuote(itk.sessionId) << ","
                   << "\"snapshotId\":" << JsonQuote(itk.snapshotId) << ","
                   << "\"contextDigest\":" << JsonQuote(itk.contextDigest) << ","
                   << "\"proposedRequirements\":" << SerializeStringArray(itk.proposedRequirements) << ","
                   << "\"constraints\":" << SerializeStringArray(itk.constraints) << ","
                   << "\"materialQuestions\":" << SerializeStringArray(itk.materialQuestions) << ","
                   << "\"assumptions\":" << SerializeStringArray(itk.assumptions) << ","
                   << "\"candidateSteps\":" << SerializeStringArray(itk.candidateSteps) << ","
                   << "\"acceptanceChecks\":" << SerializeStringArray(itk.acceptanceChecks) << ","
                   << "\"intakeDigest\":" << JsonQuote(itk.intakeDigest) << ","
                   << "\"submittedAtUtc\":" << JsonQuote(itk.submittedAtUtc)
                   << "}";
            }
            os << "],";

            os << "\"questions\":[";
            for (std::size_t i = 0; i < r.questions.size(); ++i)
            {
                auto const& q = r.questions[i];
                if (i > 0) os << ",";
                os << "{"
                   << "\"questionId\":" << JsonQuote(q.questionId) << ","
                   << "\"questionTextEn\":" << JsonQuote(q.questionTextEn) << ","
                   << "\"raisedByClis\":[";
                for (std::size_t j = 0; j < q.raisedByClis.size(); ++j)
                {
                    if (j > 0) os << ",";
                    os << static_cast<int>(q.raisedByClis[j]);
                }
                os << "],"
                   << "\"resolved\":" << (q.resolved ? "true" : "false") << ","
                   << "\"timedOut\":" << (q.timedOut ? "true" : "false") << ","
                   << "\"answerContributionId\":" << JsonQuote(q.answerContributionId) << ","
                   << "\"answerText\":" << JsonQuote(q.answerText) << ","
                   << "\"resolvedAtUtc\":" << JsonQuote(q.resolvedAtUtc)
                   << "}";
            }
            os << "],";

            os << "\"graphRevision\":";
            if (!r.graphRevision.has_value()) os << "null,";
            else
            {
                auto const& g = *r.graphRevision;
                os << "{"
                   << "\"graphId\":" << JsonQuote(g.graphId) << ","
                   << "\"approvedEpoch\":" << g.approvedEpoch << ","
                   << "\"graphRevision\":" << g.graphRevision << ","
                   << "\"planningSnapshotDigest\":" << JsonQuote(g.planningSnapshotDigest) << ","
                   << "\"graphDigest\":" << JsonQuote(g.graphDigest) << ","
                   << "\"createdAtUtc\":" << JsonQuote(g.createdAtUtc) << ","
                   << "\"taskContracts\":[";
                for (std::size_t i = 0; i < g.taskContracts.size(); ++i)
                {
                    auto const& tc = g.taskContracts[i];
                    if (i > 0) os << ",";
                    os << "{"
                       << "\"taskId\":" << JsonQuote(tc.taskId) << ","
                       << "\"approvedEpoch\":" << tc.approvedEpoch << ","
                       << "\"graphRevision\":" << tc.graphRevision << ","
                       << "\"planningSnapshotDigest\":" << JsonQuote(tc.planningSnapshotDigest) << ","
                       << "\"titleEn\":" << JsonQuote(tc.titleEn) << ","
                       << "\"scopeEn\":" << JsonQuote(tc.scopeEn) << ","
                       << "\"assignedCli\":" << static_cast<int>(tc.assignedCli) << ","
                       << "\"requirementIds\":" << SerializeStringArray(tc.requirementIds) << ","
                       << "\"decisionIds\":" << SerializeStringArray(tc.decisionIds) << ","
                       << "\"dependencyTaskIds\":" << SerializeStringArray(tc.dependencyTaskIds) << ","
                       << "\"acceptanceOracles\":" << SerializeStringArray(tc.acceptanceOracles) << ","
                       << "\"contractDigest\":" << JsonQuote(tc.contractDigest)
                       << "}";
                }
                os << "]},";
            }

            os << "\"executionPlanSnapshot\":";
            if (!r.executionPlanSnapshot.has_value()) os << "null";
            else
            {
                auto const& ps = *r.executionPlanSnapshot;
                os << "{"
                   << "\"snapshotId\":" << JsonQuote(ps.snapshotId) << ","
                   << "\"approvedEpoch\":" << ps.approvedEpoch << ","
                   << "\"graphRevision\":" << ps.graphRevision << ","
                   << "\"graphDigest\":" << JsonQuote(ps.graphDigest) << ","
                   << "\"requirementIds\":" << SerializeStringArray(ps.requirementIds) << ","
                   << "\"decisionIds\":" << SerializeStringArray(ps.decisionIds) << ","
                   << "\"taskContractDigests\":" << SerializeStringArray(ps.taskContractDigests) << ","
                   << "\"contextDigest\":" << JsonQuote(ps.contextDigest) << ","
                   << "\"createdAtUtc\":" << JsonQuote(ps.createdAtUtc)
                   << "}";
            }
            os << "}";
            return os.str();
        }

        EngineeringRequestRecord DeserializeRequest(std::string_view json)
        {
            EngineeringRequestRecord r;
            JsonCursor cur{ json, 0 };
            if (!cur.Consume('{')) return r;
            while (cur.i < cur.s.size())
            {
                cur.SkipWs();
                if (cur.i < cur.s.size() && cur.s[cur.i] == '}') { ++cur.i; break; }
                std::string k = cur.ReadString();
                cur.Consume(':');
                if (k == "requestId") r.requestId = cur.ReadString();
                else if (k == "projectId") r.projectId = cur.ReadString();
                else if (k == "contributionId") r.contributionId = cur.ReadString();
                else if (k == "submissionId") r.submissionId = cur.ReadString();
                else if (k == "operationId") r.operationId = cur.ReadString();
                else if (k == "idempotencyKey") r.idempotencyKey = cur.ReadString();
                else if (k == "approvedEpoch") r.approvedEpoch = cur.ReadU64();
                else if (k == "currentStep") r.currentStep = static_cast<WorkflowStep>(cur.ReadU64());
                else if (k == "intakeDisclosed") r.intakeDisclosed = cur.ReadBool();
                else if (k == "workRequestId") r.workRequestId = cur.ReadString();
                else if (k == "activeBarrierId") r.activeBarrierId = cur.ReadString();
                else if (k == "blockedReasonEn") r.blockedReasonEn = cur.ReadString();
                else if (k == "createdAtUtc") r.createdAtUtc = cur.ReadString();
                else if (k == "updatedAtUtc") r.updatedAtUtc = cur.ReadString();
                else if (k == "assignedSessionIds")
                {
                    auto arr = cur.ReadStringArray();
                    for (std::size_t idx = 0; idx < 3 && idx < arr.size(); ++idx)
                        r.assignedSessionIds[idx] = arr[idx];
                }
                else if (k == "councilDecisionPointIds") r.councilDecisionPointIds = cur.ReadStringArray();
                else if (k == "requestContext")
                {
                    if (cur.Consume('{'))
                    {
                        while (cur.i < cur.s.size())
                        {
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == '}') { ++cur.i; break; }
                            std::string ck = cur.ReadString();
                            cur.Consume(':');
                            if (ck == "snapshotId") r.requestContext.snapshotId = cur.ReadString();
                            else if (ck == "requestId") r.requestContext.requestId = cur.ReadString();
                            else if (ck == "projectId") r.requestContext.projectId = cur.ReadString();
                            else if (ck == "approvedEpoch") r.requestContext.approvedEpoch = cur.ReadU64();
                            else if (ck == "requestText") r.requestContext.requestText = cur.ReadString();
                            else if (ck == "attachmentDigests") r.requestContext.attachmentDigests = cur.ReadStringArray();
                            else if (ck == "contextDigest") r.requestContext.contextDigest = cur.ReadString();
                            else if (ck == "createdAtUtc") r.requestContext.createdAtUtc = cur.ReadString();
                            else cur.SkipValue();
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                        }
                    }
                }
                else if (k == "intakes")
                {
                    if (cur.Consume('['))
                    {
                        while (cur.i < cur.s.size())
                        {
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ']') { ++cur.i; break; }
                            if (!cur.Consume('{')) break;
                            CliIntakeRecord itk;
                            itk.requestId = r.requestId;
                            while (cur.i < cur.s.size())
                            {
                                cur.SkipWs();
                                if (cur.i < cur.s.size() && cur.s[cur.i] == '}') { ++cur.i; break; }
                                std::string ik = cur.ReadString();
                                cur.Consume(':');
                                if (ik == "intakeId") itk.intakeId = cur.ReadString();
                                else if (ik == "cli") itk.cli = CliAtIndex(static_cast<std::size_t>(cur.ReadU64()));
                                else if (ik == "sessionId") itk.sessionId = cur.ReadString();
                                else if (ik == "snapshotId") itk.snapshotId = cur.ReadString();
                                else if (ik == "contextDigest") itk.contextDigest = cur.ReadString();
                                else if (ik == "proposedRequirements") itk.proposedRequirements = cur.ReadStringArray();
                                else if (ik == "constraints") itk.constraints = cur.ReadStringArray();
                                else if (ik == "materialQuestions") itk.materialQuestions = cur.ReadStringArray();
                                else if (ik == "assumptions") itk.assumptions = cur.ReadStringArray();
                                else if (ik == "candidateSteps") itk.candidateSteps = cur.ReadStringArray();
                                else if (ik == "acceptanceChecks") itk.acceptanceChecks = cur.ReadStringArray();
                                else if (ik == "intakeDigest") itk.intakeDigest = cur.ReadString();
                                else if (ik == "submittedAtUtc") itk.submittedAtUtc = cur.ReadString();
                                else cur.SkipValue();
                                cur.SkipWs();
                                if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                            }
                            r.intakes.push_back(std::move(itk));
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                        }
                    }
                }
                else if (k == "questions")
                {
                    if (cur.Consume('['))
                    {
                        while (cur.i < cur.s.size())
                        {
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ']') { ++cur.i; break; }
                            if (!cur.Consume('{')) break;
                            MaterialQuestionRecord q;
                            q.requestId = r.requestId;
                            while (cur.i < cur.s.size())
                            {
                                cur.SkipWs();
                                if (cur.i < cur.s.size() && cur.s[cur.i] == '}') { ++cur.i; break; }
                                std::string qk = cur.ReadString();
                                cur.Consume(':');
                                if (qk == "questionId") q.questionId = cur.ReadString();
                                else if (qk == "questionTextEn") q.questionTextEn = cur.ReadString();
                                else if (qk == "raisedByClis")
                                {
                                    if (cur.Consume('['))
                                    {
                                        while (cur.i < cur.s.size())
                                        {
                                            cur.SkipWs();
                                            if (cur.i < cur.s.size() && cur.s[cur.i] == ']') { ++cur.i; break; }
                                            q.raisedByClis.push_back(CliAtIndex(static_cast<std::size_t>(cur.ReadU64())));
                                            cur.SkipWs();
                                            if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                                        }
                                    }
                                }
                                else if (qk == "resolved") q.resolved = cur.ReadBool();
                                else if (qk == "timedOut") q.timedOut = cur.ReadBool();
                                else if (qk == "answerContributionId") q.answerContributionId = cur.ReadString();
                                else if (qk == "answerText") q.answerText = cur.ReadString();
                                else if (qk == "resolvedAtUtc") q.resolvedAtUtc = cur.ReadString();
                                else cur.SkipValue();
                                cur.SkipWs();
                                if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                            }
                            r.questions.push_back(std::move(q));
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                        }
                    }
                }
                else if (k == "graphRevision")
                {
                    if (!cur.IsNull() && cur.Consume('{'))
                    {
                        GraphRevisionRecord g;
                        g.projectId = r.projectId;
                        g.requestId = r.requestId;
                        while (cur.i < cur.s.size())
                        {
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == '}') { ++cur.i; break; }
                            std::string gk = cur.ReadString();
                            cur.Consume(':');
                            if (gk == "graphId") g.graphId = cur.ReadString();
                            else if (gk == "approvedEpoch") g.approvedEpoch = cur.ReadU64();
                            else if (gk == "graphRevision") g.graphRevision = cur.ReadU64();
                            else if (gk == "planningSnapshotDigest") g.planningSnapshotDigest = cur.ReadString();
                            else if (gk == "graphDigest") g.graphDigest = cur.ReadString();
                            else if (gk == "createdAtUtc") g.createdAtUtc = cur.ReadString();
                            else if (gk == "taskContracts")
                            {
                                if (cur.Consume('['))
                                {
                                    while (cur.i < cur.s.size())
                                    {
                                        cur.SkipWs();
                                        if (cur.i < cur.s.size() && cur.s[cur.i] == ']') { ++cur.i; break; }
                                        if (!cur.Consume('{')) break;
                                        TaskContractDraft tc;
                                        tc.projectId = r.projectId;
                                        while (cur.i < cur.s.size())
                                        {
                                            cur.SkipWs();
                                            if (cur.i < cur.s.size() && cur.s[cur.i] == '}') { ++cur.i; break; }
                                            std::string tk = cur.ReadString();
                                            cur.Consume(':');
                                            if (tk == "taskId") tc.taskId = cur.ReadString();
                                            else if (tk == "approvedEpoch") tc.approvedEpoch = cur.ReadU64();
                                            else if (tk == "graphRevision") tc.graphRevision = cur.ReadU64();
                                            else if (tk == "planningSnapshotDigest") tc.planningSnapshotDigest = cur.ReadString();
                                            else if (tk == "titleEn") tc.titleEn = cur.ReadString();
                                            else if (tk == "scopeEn") tc.scopeEn = cur.ReadString();
                                            else if (tk == "assignedCli") tc.assignedCli = CliAtIndex(static_cast<std::size_t>(cur.ReadU64()));
                                            else if (tk == "requirementIds") tc.requirementIds = cur.ReadStringArray();
                                            else if (tk == "decisionIds") tc.decisionIds = cur.ReadStringArray();
                                            else if (tk == "dependencyTaskIds") tc.dependencyTaskIds = cur.ReadStringArray();
                                            else if (tk == "acceptanceOracles") tc.acceptanceOracles = cur.ReadStringArray();
                                            else if (tk == "contractDigest") tc.contractDigest = cur.ReadString();
                                            else cur.SkipValue();
                                            cur.SkipWs();
                                            if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                                        }
                                        g.taskContracts.push_back(std::move(tc));
                                        cur.SkipWs();
                                        if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                                    }
                                }
                            }
                            else cur.SkipValue();
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                        }
                        r.graphRevision = std::move(g);
                    }
                }
                else if (k == "executionPlanSnapshot")
                {
                    if (!cur.IsNull() && cur.Consume('{'))
                    {
                        PlanContextSnapshot ps;
                        ps.projectId = r.projectId;
                        ps.requestId = r.requestId;
                        while (cur.i < cur.s.size())
                        {
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == '}') { ++cur.i; break; }
                            std::string pk = cur.ReadString();
                            cur.Consume(':');
                            if (pk == "snapshotId") ps.snapshotId = cur.ReadString();
                            else if (pk == "approvedEpoch") ps.approvedEpoch = cur.ReadU64();
                            else if (pk == "graphRevision") ps.graphRevision = cur.ReadU64();
                            else if (pk == "graphDigest") ps.graphDigest = cur.ReadString();
                            else if (pk == "requirementIds") ps.requirementIds = cur.ReadStringArray();
                            else if (pk == "decisionIds") ps.decisionIds = cur.ReadStringArray();
                            else if (pk == "taskContractDigests") ps.taskContractDigests = cur.ReadStringArray();
                            else if (pk == "contextDigest") ps.contextDigest = cur.ReadString();
                            else if (pk == "createdAtUtc") ps.createdAtUtc = cur.ReadString();
                            else cur.SkipValue();
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                        }
                        r.executionPlanSnapshot = std::move(ps);
                    }
                }
                else cur.SkipValue();
                cur.SkipWs();
                if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
            }
            return r;
        }

        std::string SerializeBarrier(SynchronizationBarrierRecord const& b)
        {
            std::ostringstream os;
            os << "{"
               << "\"barrierId\":" << JsonQuote(b.barrierId) << ","
               << "\"projectId\":" << JsonQuote(b.projectId) << ","
               << "\"requestId\":" << JsonQuote(b.requestId) << ","
               << "\"approvedEpoch\":" << b.approvedEpoch << ","
               << "\"graphRevision\":" << b.graphRevision << ","
               << "\"planDigest\":" << JsonQuote(b.planDigest) << ","
               << "\"snapshotDigest\":" << JsonQuote(b.snapshotDigest) << ","
               << "\"contextSnapshotId\":" << JsonQuote(b.contextSnapshotId) << ","
               << "\"contextDigest\":" << JsonQuote(b.contextDigest) << ","
               << "\"state\":" << static_cast<int>(b.state) << ","
               << "\"failureReasonEn\":" << JsonQuote(b.failureReasonEn) << ","
               << "\"createdAtUtc\":" << JsonQuote(b.createdAtUtc) << ","
               << "\"updatedAtUtc\":" << JsonQuote(b.updatedAtUtc) << ","
               << "\"participants\":[";
            for (std::size_t i = 0; i < 3; ++i)
            {
                auto const& p = b.participants[i];
                if (i > 0) os << ",";
                os << "{"
                   << "\"cli\":" << static_cast<int>(p.cli) << ","
                   << "\"sessionId\":" << JsonQuote(p.sessionId) << ","
                   << "\"approvedEpoch\":" << p.approvedEpoch << ","
                   << "\"graphRevision\":" << p.graphRevision << ","
                   << "\"contextDigest\":" << JsonQuote(p.contextDigest) << ","
                   << "\"receiptId\":" << JsonQuote(p.receiptId) << ","
                   << "\"verified\":" << (p.verified ? "true" : "false") << ","
                   << "\"failureReasonEn\":" << JsonQuote(p.failureReasonEn) << ","
                   << "\"appliedAtUtc\":" << JsonQuote(p.appliedAtUtc)
                   << "}";
            }
            os << "]}";
            return os.str();
        }

        SynchronizationBarrierRecord DeserializeBarrier(std::string_view json)
        {
            SynchronizationBarrierRecord b;
            JsonCursor cur{ json, 0 };
            if (!cur.Consume('{')) return b;
            while (cur.i < cur.s.size())
            {
                cur.SkipWs();
                if (cur.i < cur.s.size() && cur.s[cur.i] == '}') { ++cur.i; break; }
                std::string k = cur.ReadString();
                cur.Consume(':');
                if (k == "barrierId") b.barrierId = cur.ReadString();
                else if (k == "projectId") b.projectId = cur.ReadString();
                else if (k == "requestId") b.requestId = cur.ReadString();
                else if (k == "approvedEpoch") b.approvedEpoch = cur.ReadU64();
                else if (k == "graphRevision") b.graphRevision = cur.ReadU64();
                else if (k == "planDigest") b.planDigest = cur.ReadString();
                else if (k == "snapshotDigest") b.snapshotDigest = cur.ReadString();
                else if (k == "contextSnapshotId") b.contextSnapshotId = cur.ReadString();
                else if (k == "contextDigest") b.contextDigest = cur.ReadString();
                else if (k == "state") b.state = static_cast<BarrierState>(cur.ReadU64());
                else if (k == "failureReasonEn") b.failureReasonEn = cur.ReadString();
                else if (k == "createdAtUtc") b.createdAtUtc = cur.ReadString();
                else if (k == "updatedAtUtc") b.updatedAtUtc = cur.ReadString();
                else if (k == "participants")
                {
                    if (cur.Consume('['))
                    {
                        std::size_t idx = 0;
                        while (cur.i < cur.s.size())
                        {
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ']') { ++cur.i; break; }
                            if (!cur.Consume('{')) break;
                            PlanApplicationRecord p;
                            while (cur.i < cur.s.size())
                            {
                                cur.SkipWs();
                                if (cur.i < cur.s.size() && cur.s[cur.i] == '}') { ++cur.i; break; }
                                std::string pk = cur.ReadString();
                                cur.Consume(':');
                                if (pk == "cli") p.cli = CliAtIndex(static_cast<std::size_t>(cur.ReadU64()));
                                else if (pk == "sessionId") p.sessionId = cur.ReadString();
                                else if (pk == "approvedEpoch") p.approvedEpoch = cur.ReadU64();
                                else if (pk == "graphRevision") p.graphRevision = cur.ReadU64();
                                else if (pk == "contextDigest") p.contextDigest = cur.ReadString();
                                else if (pk == "receiptId") p.receiptId = cur.ReadString();
                                else if (pk == "verified") p.verified = cur.ReadBool();
                                else if (pk == "failureReasonEn") p.failureReasonEn = cur.ReadString();
                                else if (pk == "appliedAtUtc") p.appliedAtUtc = cur.ReadString();
                                else cur.SkipValue();
                                cur.SkipWs();
                                if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                            }
                            if (idx < 3) b.participants[idx] = std::move(p);
                            ++idx;
                            cur.SkipWs();
                            if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
                        }
                    }
                }
                else cur.SkipValue();
                cur.SkipWs();
                if (cur.i < cur.s.size() && cur.s[cur.i] == ',') ++cur.i;
            }
            return b;
        }
    }

    // ------------------------------------------------------------------
    // Enum Text Helpers
    // ------------------------------------------------------------------

    char const* WorkflowStepText(WorkflowStep s) noexcept
    {
        switch (s)
        {
        case WorkflowStep::Initiated: return "INITIATED";
        case WorkflowStep::IntakeCollected: return "INTAKE_COLLECTED";
        case WorkflowStep::QuestionsResolved: return "QUESTIONS_RESOLVED";
        case WorkflowStep::CouncilCompleted: return "COUNCIL_COMPLETED";
        case WorkflowStep::PlanAuthorized: return "PLAN_AUTHORIZED";
        case WorkflowStep::BarrierSynchronized: return "BARRIER_SYNCHRONIZED";
        case WorkflowStep::Blocked: return "BLOCKED";
        }
        return "BLOCKED";
    }

    char const* BarrierStateText(BarrierState s) noexcept
    {
        switch (s)
        {
        case BarrierState::Created: return "CREATED";
        case BarrierState::Waiting: return "WAITING";
        case BarrierState::Satisfied: return "SATISFIED";
        case BarrierState::Invalidated: return "INVALIDATED";
        case BarrierState::Blocked: return "BLOCKED";
        case BarrierState::Released: return "RELEASED";
        }
        return "BLOCKED";
    }

    // ------------------------------------------------------------------
    // InMemoryPlanSyncRepository
    // ------------------------------------------------------------------

    bool InMemoryPlanSyncRepository::SaveRequest(EngineeringRequestRecord const& req, std::string&)
    {
        std::lock_guard lock(mutex_);
        requests_[req.requestId] = req;
        if (!req.idempotencyKey.empty())
        {
            idempotencyIndex_[req.idempotencyKey] = req.requestId;
        }
        return true;
    }

    std::optional<EngineeringRequestRecord> InMemoryPlanSyncRepository::GetRequest(std::string const& requestId) const
    {
        std::lock_guard lock(mutex_);
        auto it = requests_.find(requestId);
        if (it == requests_.end()) return std::nullopt;
        return it->second;
    }

    std::optional<EngineeringRequestRecord> InMemoryPlanSyncRepository::FindRequestByIdempotency(std::string const& key) const
    {
        std::lock_guard lock(mutex_);
        auto it = idempotencyIndex_.find(key);
        if (it == idempotencyIndex_.end()) return std::nullopt;
        auto reqIt = requests_.find(it->second);
        if (reqIt == requests_.end()) return std::nullopt;
        return reqIt->second;
    }

    bool InMemoryPlanSyncRepository::SaveBarrier(SynchronizationBarrierRecord const& barrier, std::string&)
    {
        std::lock_guard lock(mutex_);
        barriers_[barrier.barrierId] = barrier;
        return true;
    }

    std::optional<SynchronizationBarrierRecord> InMemoryPlanSyncRepository::GetBarrier(std::string const& barrierId) const
    {
        std::lock_guard lock(mutex_);
        auto it = barriers_.find(barrierId);
        if (it == barriers_.end()) return std::nullopt;
        return it->second;
    }

    bool InMemoryPlanSyncRepository::CreateContextSnapshot(
        PlanContextSnapshot const& snapshot, std::string& errorEn)
    {
        if (snapshot.snapshotId.empty() || snapshot.projectId.empty() ||
            snapshot.contextDigest.empty() || snapshot.state.empty())
        {
            errorEn = "Context snapshot requires snapshotId, projectId, contextDigest and state.";
            return false;
        }
        std::lock_guard lock(mutex_);
        if (contextSnapshots_.count(snapshot.snapshotId) > 0)
        {
            errorEn = "A context snapshot with id '" + snapshot.snapshotId + "' already exists.";
            return false;
        }
        for (auto const& [id, existing] : contextSnapshots_)
        {
            if (existing.projectId == snapshot.projectId &&
                existing.approvedEpoch == snapshot.approvedEpoch &&
                existing.contextVersion == snapshot.contextVersion)
            {
                errorEn = "A context snapshot already exists for this project, epoch and context version.";
                return false;
            }
        }
        contextSnapshots_[snapshot.snapshotId] = snapshot;
        return true;
    }

    std::optional<PlanContextSnapshot> InMemoryPlanSyncRepository::LoadContextSnapshot(
        std::string const& snapshotId) const
    {
        std::lock_guard lock(mutex_);
        auto it = contextSnapshots_.find(snapshotId);
        if (it == contextSnapshots_.end()) return std::nullopt;
        return it->second;
    }

    std::optional<PlanContextSnapshot> InMemoryPlanSyncRepository::LoadContextSnapshotByDigest(
        std::string const& projectId, std::uint64_t approvedEpoch,
        std::string const& contextDigest) const
    {
        std::lock_guard lock(mutex_);
        std::optional<PlanContextSnapshot> best;
        for (auto const& [id, snapshot] : contextSnapshots_)
        {
            if (snapshot.projectId != projectId || snapshot.approvedEpoch != approvedEpoch ||
                snapshot.contextDigest != contextDigest)
                continue;
            if (!best.has_value() || snapshot.contextVersion > best->contextVersion)
                best = snapshot;
        }
        return best;
    }

    std::vector<PlanContextSnapshot> InMemoryPlanSyncRepository::LoadContextSnapshots(
        std::string const& projectId) const
    {
        std::lock_guard lock(mutex_);
        std::vector<PlanContextSnapshot> out;
        for (auto const& [id, snapshot] : contextSnapshots_)
        {
            if (snapshot.projectId == projectId) out.push_back(snapshot);
        }
        std::sort(out.begin(), out.end(), [](auto const& a, auto const& b) {
            if (a.contextVersion != b.contextVersion) return a.contextVersion < b.contextVersion;
            return a.snapshotId < b.snapshotId;
        });
        return out;
    }

    bool InMemoryPlanSyncRepository::SaveContextApplication(PlanContextApplication const& application, std::string& errorEn)
    {
        if (application.snapshotId.empty() || application.cliKey.empty() || application.sessionId.empty())
        {
            errorEn = "Context application requires snapshotId, cliKey and sessionId.";
            return false;
        }
        if (application.state.empty())
        {
            errorEn = "Context application requires a state.";
            return false;
        }
        std::lock_guard lock(mutex_);
        if (contextSnapshots_.count(application.snapshotId) == 0)
        {
            errorEn = "Context application references a snapshot that does not exist.";
            return false;
        }

        std::string const key =
            application.snapshotId + "|" + application.cliKey + "|" + application.sessionId;
        auto it = contextApplications_.find(key);
        if (it == contextApplications_.end())
        {
            contextApplications_[key] = application;
        }
        else
        {
            // Mirrors Storage's ON CONFLICT DO UPDATE: identity fields are preserved,
            // mutable confirmation fields are replaced.
            PlanContextApplication& existing = it->second;
            existing.state = application.state;
            existing.envelopeId = application.envelopeId;
            existing.observationMethod = application.observationMethod;
            existing.errorMessage = application.errorMessage;
            existing.appliedAtUtc = application.appliedAtUtc;
            existing.updatedAtUtc = application.updatedAtUtc;
        }
        return true;
    }

    std::vector<PlanContextApplication> InMemoryPlanSyncRepository::LoadContextApplicationsForSnapshot(
        std::string const& snapshotId) const
    {
        std::lock_guard lock(mutex_);
        std::vector<PlanContextApplication> out;
        for (auto const& [key, application] : contextApplications_)
        {
            if (application.snapshotId == snapshotId) out.push_back(application);
        }
        std::sort(out.begin(), out.end(), [](auto const& a, auto const& b) {
            if (a.cliKey != b.cliKey) return a.cliKey < b.cliKey;
            return a.sessionId < b.sessionId;
        });
        return out;
    }

    ContextBarrierQuery InMemoryPlanSyncRepository::QueryContextBarrier(
        std::string const& projectId, std::uint64_t approvedEpoch, std::string const& contextDigest) const
    {
        std::lock_guard lock(mutex_);
        ContextBarrierQuery out;
        std::string const identity = projectId + "|" + std::to_string(approvedEpoch) + "|" + contextDigest;

        std::optional<PlanContextSnapshot> snapshot;
        for (auto const& [id, candidate] : contextSnapshots_)
        {
            if (candidate.projectId != projectId || candidate.approvedEpoch != approvedEpoch ||
                candidate.contextDigest != contextDigest)
                continue;
            if (!snapshot.has_value() || candidate.contextVersion > snapshot->contextVersion)
                snapshot = candidate;
        }
        if (!snapshot.has_value())
        {
            out.reasonEn = "No context snapshot exists for the requested project, epoch and digest.";
            return out;
        }

        out.snapshotFound = true;
        out.snapshotId = snapshot->snapshotId;
        out.snapshotValid =
            snapshot->state == "FROZEN" || snapshot->state == "DELIVERED" || snapshot->state == "APPLIED";
        // The stored label is a claim, not proof: derive coverage from the
        // manifest and the reference identities this record actually carries.
        // Keep the minimum of the two: a caller that narrowed the label knew
        // something the manifest does not show, so derivation must never widen
        // past it, and a stored COMPLETE over bad evidence must not widen either.
        auto const coverage = EvaluateSnapshotCoverage(*snapshot);
        out.completeCoverage =
            snapshot->coverageResult == "COMPLETE" && coverage.label == "COMPLETE";
        bool const invalidated = invalidatedContexts_.count(identity) > 0;

        static char const* const kRequiredClis[] = { "hermes", "kilo-code", "claude-code" };
        for (char const* cliKey : kRequiredClis)
        {
            bool applied = false;
            for (auto const& [key, app] : contextApplications_)
            {
                if (app.snapshotId == out.snapshotId && app.cliKey == cliKey &&
                    app.projectId == projectId && app.approvedEpoch == approvedEpoch &&
                    app.contextDigest == contextDigest && app.state == "APPLIED")
                {
                    applied = true;
                    break;
                }
            }
            if (!applied) out.missingOrStaleClis.push_back(cliKey);
        }

        out.allApplied = out.snapshotFound && out.snapshotValid &&
                         out.completeCoverage && out.missingOrStaleClis.empty() && !invalidated;
        if (out.allApplied)
        {
            out.reasonEn = "All three CLIs applied the context snapshot.";
        }
        else
        {
            out.reasonEn = "Synchronization barrier not satisfied";
            if (invalidated) out.reasonEn += ": context records were invalidated";
            if (!out.snapshotValid) out.reasonEn += ": snapshot state is '" + snapshot->state + "'";
            if (!out.completeCoverage)
                out.reasonEn += ": coverage is not COMPLETE ('" + snapshot->coverageResult +
                    "' stored, '" + coverage.label + "' derived)";
            if (!out.missingOrStaleClis.empty())
            {
                out.reasonEn += ": no APPLIED application for";
                for (auto const& cli : out.missingOrStaleClis) out.reasonEn += " " + cli;
            }
            out.reasonEn += ".";
        }
        return out;
    }

    bool InMemoryPlanSyncRepository::AllThreeContextApplied(
        std::string const& projectId, std::uint64_t approvedEpoch,
        std::string const& contextDigest) const
    {
        return QueryContextBarrier(projectId, approvedEpoch, contextDigest).allApplied;
    }

    ContextInvalidationResult InMemoryPlanSyncRepository::InvalidateProjectContexts(
        std::string const& projectId, std::optional<std::uint64_t> approvedEpoch, std::string const& reason)
    {
        std::lock_guard lock(mutex_);
        ContextInvalidationResult out;
        out.ok = true;

        for (auto& [key, app] : contextApplications_)
        {
            if (app.projectId != projectId) continue;
            if (approvedEpoch.has_value() && app.approvedEpoch != *approvedEpoch) continue;
            if (app.state == "STALE" || app.state == "FAILED") continue;
            app.state = "STALE";
            app.errorMessage = reason;
        }
        for (auto& [id, snapshot] : contextSnapshots_)
        {
            if (snapshot.projectId != projectId) continue;
            if (approvedEpoch.has_value() && snapshot.approvedEpoch != *approvedEpoch) continue;
            if (snapshot.state == "STALE" || snapshot.state == "FAILED") continue;
            snapshot.state = "STALE";
            snapshot.errorMessage = reason;
            std::string const identity = snapshot.projectId + "|" +
                std::to_string(snapshot.approvedEpoch) + "|" + snapshot.contextDigest;
            invalidatedContexts_.insert(identity);
            ++out.snapshotsInvalidated;
        }
        return out;
    }

    bool InMemoryPlanSyncRepository::CreateApplicationNonce(
        ApplicationNonce const& nonce, std::string& errorEn)
    {
        std::lock_guard lock(mutex_);
        if (nonce.nonce.empty())
        {
            errorEn = "An application nonce value is required.";
            return false;
        }
        if (applicationNonces_.count(nonce.nonce) != 0)
        {
            errorEn = "An application nonce with this value already exists.";
            return false;
        }
        // Only the newest challenge for one (barrier, CLI, session) stays usable.
        for (auto& entry : applicationNonces_)
        {
            ApplicationNonce& existing = entry.second;
            if (existing.state == "ISSUED" && existing.barrierId == nonce.barrierId &&
                existing.cliKey == nonce.cliKey && existing.sessionId == nonce.sessionId)
            {
                existing.state = "EXPIRED";
                existing.consumedAtUtc = UtcTimestampNow();
            }
        }
        applicationNonces_[nonce.nonce] = nonce;
        return true;
    }

    std::optional<ApplicationNonce> InMemoryPlanSyncRepository::LoadApplicationNonce(
        std::string const& nonce) const
    {
        std::lock_guard lock(mutex_);
        auto const it = applicationNonces_.find(nonce);
        if (it == applicationNonces_.end()) return std::nullopt;
        return it->second;
    }

    ApplicationEvidenceStoreResult InMemoryPlanSyncRepository::RecordApplicationEvidence(
        ApplicationNonce const& expected, ApplicationReceipt const& receipt, std::string& /*errorEn*/)
    {
        std::lock_guard lock(mutex_);
        ApplicationEvidenceStoreResult out;
        auto it = applicationNonces_.find(expected.nonce);
        if (it == applicationNonces_.end())
        {
            out.errorCode = "NONCE_UNKNOWN";
            out.reasonEn = "No application nonce with this value exists; the evidence is not accepted.";
            return out;
        }
        ApplicationNonce& nonce = it->second;
        out.nonce = nonce;
        if (nonce.state == "EXPIRED")
        {
            out.errorCode = "NONCE_EXPIRED";
            out.reasonEn = "The application nonce has expired; the evidence is not accepted.";
            return out;
        }
        if (nonce.state == "CONSUMED")
        {
            out.ok = true;
            out.replayed = true;
            auto const original = applicationReceipts_.find(nonce.consumedReceiptId);
            if (original != applicationReceipts_.end()) out.receipt = original->second;
            out.reasonEn = "The application nonce was already consumed; the original receipt is linked.";
            return out;
        }

        std::string mismatch;
        if (nonce.barrierId != expected.barrierId) mismatch = "barrierId";
        else if (nonce.projectId != expected.projectId) mismatch = "projectId";
        else if (nonce.requestId != expected.requestId) mismatch = "requestId";
        else if (nonce.cliKey != expected.cliKey) mismatch = "cliKey";
        else if (nonce.sessionId != expected.sessionId) mismatch = "sessionId";
        else if (nonce.approvedEpoch != expected.approvedEpoch) mismatch = "approvedEpoch";
        else if (nonce.graphRevision != expected.graphRevision) mismatch = "graphRevision";
        else if (nonce.planDigest != expected.planDigest) mismatch = "planDigest";
        else if (nonce.contextDigest != expected.contextDigest) mismatch = "contextDigest";
        else if (nonce.snapshotDigest != expected.snapshotDigest) mismatch = "snapshotDigest";
        if (!mismatch.empty())
        {
            // The receipt records the nonce's real identity; the mismatched
            // presentation is described by the failure reason instead.
            ApplicationReceipt blocked;
            blocked.receiptId = receipt.receiptId;
            blocked.barrierId = nonce.barrierId;
            blocked.projectId = nonce.projectId;
            blocked.requestId = nonce.requestId;
            blocked.cliKey = nonce.cliKey;
            blocked.sessionId = nonce.sessionId;
            blocked.approvedEpoch = nonce.approvedEpoch;
            blocked.graphRevision = nonce.graphRevision;
            blocked.planDigest = nonce.planDigest;
            blocked.contextDigest = nonce.contextDigest;
            blocked.snapshotDigest = nonce.snapshotDigest;
            blocked.nonce = nonce.nonce;
            blocked.observationMethod = receipt.observationMethod;
            blocked.evidenceDigest = receipt.evidenceDigest;
            blocked.appliedAtUtc = receipt.appliedAtUtc;
            blocked.createdAtUtc = receipt.createdAtUtc;
            blocked.receiptState = "BLOCKED";
            blocked.failureReasonEn =
                "The application nonce does not match the barrier baseline field '" + mismatch + "'.";
            applicationReceipts_[blocked.receiptId] = blocked;
            nonce.state = "CONSUMED";
            nonce.consumedReceiptId = blocked.receiptId;
            nonce.consumedAtUtc = UtcTimestampNow();
            out.errorCode = "NONCE_MISMATCH";
            out.reasonEn = blocked.failureReasonEn;
            out.receipt = blocked;
            return out;
        }

        // A receipt may not name a different object than the nonce it answers.
        if (receipt.barrierId != nonce.barrierId || receipt.projectId != nonce.projectId ||
            receipt.cliKey != nonce.cliKey || receipt.sessionId != nonce.sessionId)
            throw std::runtime_error(
                "Plan application receipt identity does not match its nonce; nothing was recorded.");

        for (auto const& entry : applicationReceipts_)
        {
            ApplicationReceipt const& existing = entry.second;
            if (existing.barrierId != receipt.barrierId || existing.cliKey != receipt.cliKey ||
                existing.sessionId != receipt.sessionId || existing.receiptState != receipt.receiptState)
                continue;
            // An APPLIED receipt is unique per (barrier, CLI, session); other
            // states are idempotent only for identical evidence.
            if (existing.receiptState == "APPLIED" || existing.evidenceDigest == receipt.evidenceDigest)
            {
                nonce.state = "CONSUMED";
                nonce.consumedReceiptId = existing.receiptId;
                nonce.consumedAtUtc = UtcTimestampNow();
                out.ok = true;
                out.duplicate = true;
                out.nonceAccepted = true;
                out.receipt = existing;
                return out;
            }
        }

        applicationReceipts_[receipt.receiptId] = receipt;
        nonce.state = "CONSUMED";
        nonce.consumedReceiptId = receipt.receiptId;
        nonce.consumedAtUtc = UtcTimestampNow();
        out.ok = true;
        out.nonceAccepted = true;
        out.receipt = receipt;
        return out;
    }

    std::vector<ApplicationReceipt> InMemoryPlanSyncRepository::LoadApplicationReceipts(
        std::string const& barrierId) const
    {
        std::lock_guard lock(mutex_);
        std::vector<ApplicationReceipt> out;
        for (auto const& entry : applicationReceipts_)
        {
            if (entry.second.barrierId == barrierId) out.push_back(entry.second);
        }
        std::sort(out.begin(), out.end(), [](auto const& a, auto const& b) {
            if (a.createdAtUtc != b.createdAtUtc) return a.createdAtUtc < b.createdAtUtc;
            return a.receiptId < b.receiptId;
        });
        return out;
    }

    // ------------------------------------------------------------------
    // SqlitePlanSyncRepository (delegates all durable state to Storage)
    // ------------------------------------------------------------------

    struct SqlitePlanSyncRepository::Impl
    {
        mayasaba::Storage& storage;

        explicit Impl(mayasaba::Storage& s)
            : storage(s)
        {
        }
    };

    namespace
    {
        std::string CliKeyString(gateway::Cli cli)
        {
            switch (cli)
            {
            case gateway::Cli::Hermes: return "hermes";
            case gateway::Cli::KiloCode: return "kilo-code";
            case gateway::Cli::ClaudeCode: return "claude-code";
            }
            return "hermes";
        }

        PlanContextSnapshot ToPlanContextSnapshot(ContextSnapshotRecord const& record)
        {
            PlanContextSnapshot snapshot;
            snapshot.snapshotId = record.snapshotId;
            snapshot.projectId = record.projectId;
            snapshot.approvedEpoch = record.approvedEpoch;
            snapshot.contextVersion = record.contextVersion;
            snapshot.graphRevision = record.graphRevision;
            snapshot.purpose = record.purpose;
            snapshot.coverageResult = record.coverageResult;
            snapshot.state = record.state;
            snapshot.canonicalPayload = record.canonicalPayload;
            snapshot.sourceManifestJson = record.sourceManifestJson;
            snapshot.omittedDependenciesJson = record.omittedDependenciesJson;
            snapshot.contextDigest = record.contextDigest;
            snapshot.errorMessage = record.errorMessage;
            snapshot.createdAtUtc = record.createdAtUtc;
            snapshot.updatedAtUtc = record.updatedAtUtc;
            return snapshot;
        }

        ContextSnapshotRecord ToStorageContextSnapshot(PlanContextSnapshot const& snapshot)
        {
            ContextSnapshotRecord record;
            record.snapshotId = snapshot.snapshotId;
            record.projectId = snapshot.projectId;
            record.approvedEpoch = snapshot.approvedEpoch;
            record.contextVersion = snapshot.contextVersion;
            record.graphRevision = snapshot.graphRevision;
            record.purpose = snapshot.purpose;
            record.coverageResult = snapshot.coverageResult;
            record.state = snapshot.state;
            record.canonicalPayload = snapshot.canonicalPayload;
            record.contextDigest = snapshot.contextDigest;
            record.sourceManifestJson = snapshot.sourceManifestJson;
            record.omittedDependenciesJson = snapshot.omittedDependenciesJson;
            record.errorMessage = snapshot.errorMessage;
            record.createdAtUtc = snapshot.createdAtUtc;
            record.updatedAtUtc = snapshot.updatedAtUtc;
            return record;
        }

        PlanContextApplication ToPlanContextApplication(ContextApplicationRecord const& record)
        {
            PlanContextApplication application;
            application.applicationId = record.applicationId;
            application.snapshotId = record.snapshotId;
            application.projectId = record.projectId;
            application.approvedEpoch = record.approvedEpoch;
            application.contextDigest = record.contextDigest;
            application.cliKey = record.cliKey;
            application.sessionId = record.sessionId;
            application.state = record.state;
            application.envelopeId = record.envelopeId;
            application.observationMethod = record.observationMethod;
            application.errorMessage = record.errorMessage;
            application.appliedAtUtc = record.appliedAtUtc;
            application.updatedAtUtc = record.updatedAtUtc;
            return application;
        }

        PlanApplicationNonceRecord ToStorageNonce(ApplicationNonce const& nonce)
        {
            PlanApplicationNonceRecord record;
            record.nonce = nonce.nonce;
            record.barrierId = nonce.barrierId;
            record.projectId = nonce.projectId;
            record.requestId = nonce.requestId;
            record.cliKey = nonce.cliKey;
            record.sessionId = nonce.sessionId;
            record.approvedEpoch = nonce.approvedEpoch;
            record.graphRevision = nonce.graphRevision;
            record.planDigest = nonce.planDigest;
            record.contextDigest = nonce.contextDigest;
            record.snapshotDigest = nonce.snapshotDigest;
            record.state = nonce.state;
            record.consumedReceiptId = nonce.consumedReceiptId;
            record.issuedAtUtc = nonce.issuedAtUtc;
            record.consumedAtUtc = nonce.consumedAtUtc;
            return record;
        }

        ApplicationNonce ToApplicationNonce(PlanApplicationNonceRecord const& record)
        {
            ApplicationNonce nonce;
            nonce.nonce = record.nonce;
            nonce.barrierId = record.barrierId;
            nonce.projectId = record.projectId;
            nonce.requestId = record.requestId;
            nonce.cliKey = record.cliKey;
            nonce.sessionId = record.sessionId;
            nonce.approvedEpoch = record.approvedEpoch;
            nonce.graphRevision = record.graphRevision;
            nonce.planDigest = record.planDigest;
            nonce.contextDigest = record.contextDigest;
            nonce.snapshotDigest = record.snapshotDigest;
            nonce.state = record.state;
            nonce.consumedReceiptId = record.consumedReceiptId;
            nonce.issuedAtUtc = record.issuedAtUtc;
            nonce.consumedAtUtc = record.consumedAtUtc;
            return nonce;
        }

        PlanApplicationReceiptRecord ToStorageReceipt(ApplicationReceipt const& receipt)
        {
            PlanApplicationReceiptRecord record;
            record.receiptId = receipt.receiptId;
            record.barrierId = receipt.barrierId;
            record.projectId = receipt.projectId;
            record.requestId = receipt.requestId;
            record.cliKey = receipt.cliKey;
            record.sessionId = receipt.sessionId;
            record.approvedEpoch = receipt.approvedEpoch;
            record.graphRevision = receipt.graphRevision;
            record.planDigest = receipt.planDigest;
            record.contextDigest = receipt.contextDigest;
            record.snapshotDigest = receipt.snapshotDigest;
            record.nonce = receipt.nonce;
            record.receiptState = receipt.receiptState;
            record.observationMethod = receipt.observationMethod;
            record.evidenceDigest = receipt.evidenceDigest;
            record.failureReasonEn = receipt.failureReasonEn;
            record.appliedAtUtc = receipt.appliedAtUtc;
            record.createdAtUtc = receipt.createdAtUtc;
            return record;
        }

        ApplicationReceipt ToApplicationReceipt(PlanApplicationReceiptRecord const& record)
        {
            ApplicationReceipt receipt;
            receipt.receiptId = record.receiptId;
            receipt.barrierId = record.barrierId;
            receipt.projectId = record.projectId;
            receipt.requestId = record.requestId;
            receipt.cliKey = record.cliKey;
            receipt.sessionId = record.sessionId;
            receipt.approvedEpoch = record.approvedEpoch;
            receipt.graphRevision = record.graphRevision;
            receipt.planDigest = record.planDigest;
            receipt.contextDigest = record.contextDigest;
            receipt.snapshotDigest = record.snapshotDigest;
            receipt.nonce = record.nonce;
            receipt.receiptState = record.receiptState;
            receipt.observationMethod = record.observationMethod;
            receipt.evidenceDigest = record.evidenceDigest;
            receipt.failureReasonEn = record.failureReasonEn;
            receipt.appliedAtUtc = record.appliedAtUtc;
            receipt.createdAtUtc = record.createdAtUtc;
            return receipt;
        }
    }

    SqlitePlanSyncRepository::SqlitePlanSyncRepository(mayasaba::Storage& storage)
        : impl_(std::make_unique<Impl>(storage))
    {
    }

    SqlitePlanSyncRepository::~SqlitePlanSyncRepository() = default;

    bool SqlitePlanSyncRepository::SaveRequest(EngineeringRequestRecord const& req, std::string& errorEn)
    {
        try
        {
            EngineeringRequestStorageRecord s;
            s.requestId = req.requestId;
            s.projectId = req.projectId;
            s.idempotencyKey = req.idempotencyKey;
            s.currentStep = static_cast<int>(req.currentStep);
            s.payloadJson = SerializeRequest(req);

            if (!req.requestContext.snapshotId.empty())
            {
                RequestContextSnapshotRow rc;
                rc.snapshotId = req.requestContext.snapshotId;
                rc.requestId = req.requestId;
                rc.projectId = req.projectId;
                rc.approvedEpoch = req.requestContext.approvedEpoch;
                rc.requestText = req.requestContext.requestText;
                rc.attachmentDigestsJson = SerializeStringArray(req.requestContext.attachmentDigests);
                rc.contextDigest = req.requestContext.contextDigest;
                rc.createdAtUtc = req.requestContext.createdAtUtc;
                s.requestContext = std::move(rc);
            }

            for (auto const& itk : req.intakes)
            {
                CliIntakeRow row;
                row.intakeId = itk.intakeId;
                row.requestId = req.requestId;
                row.projectId = req.projectId;
                row.cliKey = CliKeyString(itk.cli);
                row.sessionId = itk.sessionId;
                row.snapshotId = itk.snapshotId;
                row.contextDigest = itk.contextDigest;
                row.intakeDigest = itk.intakeDigest;
                row.payloadJson = SerializeStringArray(itk.proposedRequirements);
                row.submittedAtUtc = itk.submittedAtUtc;
                s.intakes.push_back(std::move(row));
            }

            for (auto const& q : req.questions)
            {
                MaterialQuestionRow row;
                row.questionId = q.questionId;
                row.requestId = req.requestId;
                row.projectId = req.projectId;
                row.questionTextEn = q.questionTextEn;
                std::vector<std::string> cliNames;
                for (auto c : q.raisedByClis) cliNames.push_back(CliKeyString(c));
                row.raisedByClisJson = SerializeStringArray(cliNames);
                row.resolved = q.resolved;
                row.timedOut = q.timedOut;
                row.answerContributionId = q.answerContributionId;
                row.answerText = q.answerText;
                row.resolvedAtUtc = q.resolvedAtUtc;
                s.questions.push_back(std::move(row));
            }

            if (req.graphRevision.has_value())
            {
                auto const& g = *req.graphRevision;
                PlanGraphRevisionRow gr;
                gr.graphId = g.graphId;
                gr.projectId = req.projectId;
                gr.requestId = req.requestId;
                gr.approvedEpoch = g.approvedEpoch;
                gr.graphRevision = g.graphRevision;
                gr.planningSnapshotDigest = g.planningSnapshotDigest;
                gr.graphDigest = g.graphDigest;
                gr.createdAtUtc = g.createdAtUtc;
                for (auto const& tc : g.taskContracts)
                {
                    TaskContractDraftRow tr;
                    tr.taskId = tc.taskId;
                    tr.graphId = g.graphId;
                    tr.projectId = req.projectId;
                    tr.requestId = req.requestId;
                    tr.approvedEpoch = tc.approvedEpoch;
                    tr.graphRevision = tc.graphRevision;
                    tr.planningSnapshotDigest = tc.planningSnapshotDigest;
                    tr.titleEn = tc.titleEn;
                    tr.scopeEn = tc.scopeEn;
                    tr.assignedCli = CliKeyString(tc.assignedCli);
                    tr.contractDigest = tc.contractDigest;
                    tr.payloadJson = SerializeStringArray(tc.acceptanceOracles);
                    gr.taskContracts.push_back(std::move(tr));
                }
                s.graphRevision = std::move(gr);
            }

            impl_->storage.SaveEngineeringRequest(s);
            return true;
        }
        catch (std::exception const& ex)
        {
            errorEn = ex.what();
            return false;
        }
    }

    std::optional<EngineeringRequestRecord> SqlitePlanSyncRepository::GetRequest(std::string const& requestId) const
    {
        auto rec = impl_->storage.GetEngineeringRequest(requestId);
        if (!rec.has_value()) return std::nullopt;
        return DeserializeRequest(rec->payloadJson);
    }

    std::optional<EngineeringRequestRecord> SqlitePlanSyncRepository::FindRequestByIdempotency(std::string const& key) const
    {
        auto rec = impl_->storage.FindEngineeringRequestByIdempotency(key);
        if (!rec.has_value()) return std::nullopt;
        return DeserializeRequest(rec->payloadJson);
    }

    bool SqlitePlanSyncRepository::SaveBarrier(SynchronizationBarrierRecord const& b, std::string& errorEn)
    {
        try
        {
            SynchronizationBarrierStorageRecord s;
            s.barrierId = b.barrierId;
            s.projectId = b.projectId;
            s.requestId = b.requestId;
            s.state = static_cast<int>(b.state);
            s.payloadJson = SerializeBarrier(b);
            for (auto const& p : b.participants)
            {
                CliPlanApplicationRow app;
                app.barrierId = b.barrierId;
                app.projectId = b.projectId;
                app.requestId = b.requestId;
                app.cliKey = CliKeyString(p.cli);
                app.sessionId = p.sessionId;
                app.approvedEpoch = p.approvedEpoch;
                app.graphRevision = p.graphRevision;
                app.contextDigest = p.contextDigest;
                app.receiptId = p.receiptId;
                app.verified = p.verified;
                app.failureReasonEn = p.failureReasonEn;
                app.appliedAtUtc = p.appliedAtUtc;
                s.applications.push_back(std::move(app));
            }
            impl_->storage.SaveSynchronizationBarrier(s);
            return true;
        }
        catch (std::exception const& ex)
        {
            errorEn = ex.what();
            return false;
        }
    }

    std::optional<SynchronizationBarrierRecord> SqlitePlanSyncRepository::GetBarrier(std::string const& barrierId) const
    {
        auto rec = impl_->storage.GetSynchronizationBarrier(barrierId);
        if (!rec.has_value()) return std::nullopt;
        return DeserializeBarrier(rec->payloadJson);
    }

    bool SqlitePlanSyncRepository::CreateContextSnapshot(
        PlanContextSnapshot const& snapshot, std::string& errorEn)
    {
        try
        {
            impl_->storage.CreateContextSnapshot(ToStorageContextSnapshot(snapshot));
            return true;
        }
        catch (std::exception const& ex)
        {
            errorEn = ex.what();
            return false;
        }
    }

    std::optional<PlanContextSnapshot> SqlitePlanSyncRepository::LoadContextSnapshot(
        std::string const& snapshotId) const
    {
        auto record = impl_->storage.LoadContextSnapshot(snapshotId);
        if (!record.has_value()) return std::nullopt;
        return ToPlanContextSnapshot(*record);
    }

    std::optional<PlanContextSnapshot> SqlitePlanSyncRepository::LoadContextSnapshotByDigest(
        std::string const& projectId, std::uint64_t approvedEpoch,
        std::string const& contextDigest) const
    {
        auto record = impl_->storage.LoadContextSnapshotByDigest(
            projectId, approvedEpoch, contextDigest);
        if (!record.has_value()) return std::nullopt;
        return ToPlanContextSnapshot(*record);
    }

    std::vector<PlanContextSnapshot> SqlitePlanSyncRepository::LoadContextSnapshots(
        std::string const& projectId) const
    {
        std::vector<PlanContextSnapshot> out;
        for (auto const& record : impl_->storage.LoadContextSnapshots(projectId))
            out.push_back(ToPlanContextSnapshot(record));
        return out;
    }

    bool SqlitePlanSyncRepository::SaveContextApplication(PlanContextApplication const& a, std::string& errorEn)
    {
        try
        {
            ContextApplicationRecord rec;
            rec.applicationId = a.applicationId;
            rec.snapshotId = a.snapshotId;
            rec.projectId = a.projectId;
            rec.approvedEpoch = a.approvedEpoch;
            rec.contextDigest = a.contextDigest;
            rec.cliKey = a.cliKey;
            rec.sessionId = a.sessionId;
            rec.state = a.state;
            rec.envelopeId = a.envelopeId;
            rec.observationMethod = a.observationMethod;
            rec.errorMessage = a.errorMessage;
            rec.appliedAtUtc = a.appliedAtUtc;
            rec.updatedAtUtc = a.updatedAtUtc;
            impl_->storage.UpsertContextApplication(rec);
            return true;
        }
        catch (std::exception const& ex)
        {
            errorEn = ex.what();
            return false;
        }
    }

    std::vector<PlanContextApplication> SqlitePlanSyncRepository::LoadContextApplicationsForSnapshot(
        std::string const& snapshotId) const
    {
        std::vector<PlanContextApplication> out;
        for (auto const& record : impl_->storage.LoadContextApplicationsForSnapshot(snapshotId))
            out.push_back(ToPlanContextApplication(record));
        return out;
    }

    ContextBarrierQuery SqlitePlanSyncRepository::QueryContextBarrier(
        std::string const& projectId, std::uint64_t approvedEpoch, std::string const& contextDigest) const
    {
        ContextBarrierQuery out;
        try
        {
            auto const status = impl_->storage.QueryContextBarrier(projectId, approvedEpoch, contextDigest);
            out.allApplied = status.allApplied;
            out.snapshotFound = status.snapshotFound;
            out.snapshotValid = status.snapshotValid;
            out.completeCoverage = status.completeCoverage;
            out.snapshotId = status.snapshotId;
            out.missingOrStaleClis = status.missingOrStaleClis;
            out.reasonEn = status.reasonEn;

            // Storage's projection reads the stored label. Re-derive coverage
            // from the reloaded row before this projection can satisfy a
            // complete-context gate; a caller that does not go through
            // ContextSynchronizer must not get a weaker answer.
            if (out.snapshotFound && out.completeCoverage)
            {
                auto const record =
                    impl_->storage.LoadContextSnapshotByDigest(projectId, approvedEpoch, contextDigest);
                if (!record.has_value())
                {
                    out.completeCoverage = false;
                    out.reasonEn =
                        "The context snapshot could not be reloaded to validate its coverage.";
                }
                else if (record->snapshotId != out.snapshotId ||
                         record->projectId != projectId ||
                         record->approvedEpoch != approvedEpoch ||
                         record->contextDigest != contextDigest)
                {
                    out.completeCoverage = false;
                    out.reasonEn =
                        "The reloaded context snapshot does not match the barrier identity.";
                }
                else
                {
                    auto const derived = EvaluateSnapshotCoverage(ToPlanContextSnapshot(*record));
                    if (derived.label != "COMPLETE")
                    {
                        out.completeCoverage = false;
                        out.reasonEn =
                            "Stored coverage is COMPLETE but the source manifest does not prove it: " +
                            derived.reasonEn;
                    }
                }
            }
            if (!out.completeCoverage) out.allApplied = false;
        }
        catch (std::exception const& ex)
        {
            out.queried = false;
            out.allApplied = false;
            out.snapshotValid = false;
            out.completeCoverage = false;
            out.reasonEn = ex.what();
        }
        return out;
    }

    bool SqlitePlanSyncRepository::AllThreeContextApplied(
        std::string const& projectId, std::uint64_t approvedEpoch,
        std::string const& contextDigest) const
    {
        // Route through the validated projection above; Storage's own helper
        // reads the stored label and must not be the last word on coverage.
        return QueryContextBarrier(projectId, approvedEpoch, contextDigest).allApplied;
    }

    ContextInvalidationResult SqlitePlanSyncRepository::InvalidateProjectContexts(
        std::string const& projectId, std::optional<std::uint64_t> approvedEpoch, std::string const& reason)
    {
        ContextInvalidationResult out;
        try
        {
            out.snapshotsInvalidated =
                impl_->storage.InvalidateProjectContexts(projectId, approvedEpoch, reason);
            out.ok = true;
        }
        catch (std::exception const& ex)
        {
            out.ok = false;
            out.errorEn = ex.what();
        }
        return out;
    }

    bool SqlitePlanSyncRepository::CreateApplicationNonce(
        ApplicationNonce const& nonce, std::string& errorEn)
    {
        try
        {
            impl_->storage.CreateApplicationNonce(ToStorageNonce(nonce));
            return true;
        }
        catch (std::exception const& ex)
        {
            errorEn = ex.what();
            return false;
        }
    }

    std::optional<ApplicationNonce> SqlitePlanSyncRepository::LoadApplicationNonce(
        std::string const& nonce) const
    {
        auto const record = impl_->storage.LoadApplicationNonce(nonce);
        if (!record.has_value()) return std::nullopt;
        return ToApplicationNonce(*record);
    }

    ApplicationEvidenceStoreResult SqlitePlanSyncRepository::RecordApplicationEvidence(
        ApplicationNonce const& expected, ApplicationReceipt const& receipt, std::string& errorEn)
    {
        try
        {
            auto const stored = impl_->storage.RecordPlanApplicationEvidence(
                ToStorageNonce(expected), ToStorageReceipt(receipt));
            ApplicationEvidenceStoreResult out;
            out.ok = stored.ok;
            out.duplicate = stored.duplicate;
            out.replayed = stored.replayed;
            out.nonceAccepted = stored.nonceAccepted;
            out.errorCode = stored.errorCode;
            out.reasonEn = stored.reasonEn;
            if (stored.receipt) out.receipt = ToApplicationReceipt(*stored.receipt);
            if (stored.nonce) out.nonce = ToApplicationNonce(*stored.nonce);
            return out;
        }
        catch (std::exception const& ex)
        {
            errorEn = ex.what();
            ApplicationEvidenceStoreResult out;
            out.errorCode = "INTERNAL_ERROR";
            out.reasonEn = ex.what();
            return out;
        }
    }

    std::vector<ApplicationReceipt> SqlitePlanSyncRepository::LoadApplicationReceipts(
        std::string const& barrierId) const
    {
        std::vector<ApplicationReceipt> out;
        for (auto const& record : impl_->storage.LoadPlanApplicationReceipts(barrierId))
            out.push_back(ToApplicationReceipt(record));
        return out;
    }

    // ------------------------------------------------------------------
    // Digest Helpers
    // ------------------------------------------------------------------

    std::optional<std::string> PlanSyncService::ComputeRequestContextDigest(RequestContextSnapshot const& snap)
    {
        std::ostringstream os;
        os << "{"
           << "\"project_id\":" << JsonQuote(snap.projectId) << ","
           << "\"request_id\":" << JsonQuote(snap.requestId) << ","
           << "\"approved_epoch\":\"" << snap.approvedEpoch << "\","
           << "\"request_text\":" << JsonQuote(snap.requestText) << ","
           << "\"attachment_digests\":" << SortedUniqueJsonArray(snap.attachmentDigests)
           << "}";
        return ComputeJcsSha256(os.str());
    }

    std::optional<std::string> PlanSyncService::ComputeTaskContractDigest(TaskContractDraft const& d)
    {
        std::ostringstream os;
        os << "{"
           << "\"task_id\":" << JsonQuote(d.taskId) << ","
           << "\"project_id\":" << JsonQuote(d.projectId) << ","
           << "\"approved_epoch\":\"" << d.approvedEpoch << "\","
           << "\"graph_revision\":\"" << d.graphRevision << "\","
           << "\"planning_snapshot_digest\":" << JsonQuote(d.planningSnapshotDigest) << ","
           << "\"title_en\":" << JsonQuote(d.titleEn) << ","
           << "\"scope_en\":" << JsonQuote(d.scopeEn) << ","
           << "\"assigned_cli\":" << JsonQuote(gateway::CliKey(d.assignedCli)) << ","
           << "\"requirement_ids\":" << SortedUniqueJsonArray(d.requirementIds) << ","
           << "\"decision_ids\":" << SortedUniqueJsonArray(d.decisionIds) << ","
           << "\"dependency_task_ids\":" << SortedUniqueJsonArray(d.dependencyTaskIds) << ","
           << "\"acceptance_oracles\":" << SortedUniqueJsonArray(d.acceptanceOracles)
           << "}";
        return ComputeJcsSha256(os.str());
    }

    std::optional<std::string> PlanSyncService::ComputeGraphDigest(GraphRevisionRecord const& g)
    {
        std::vector<std::string> contractDigests;
        contractDigests.reserve(g.taskContracts.size());
        for (auto const& tc : g.taskContracts) contractDigests.push_back(tc.contractDigest);

        std::ostringstream os;
        os << "{"
           << "\"graph_id\":" << JsonQuote(g.graphId) << ","
           << "\"project_id\":" << JsonQuote(g.projectId) << ","
           << "\"request_id\":" << JsonQuote(g.requestId) << ","
           << "\"approved_epoch\":\"" << g.approvedEpoch << "\","
           << "\"graph_revision\":\"" << g.graphRevision << "\","
           << "\"planning_snapshot_digest\":" << JsonQuote(g.planningSnapshotDigest) << ","
           << "\"task_contract_digests\":" << SortedUniqueJsonArray(contractDigests)
           << "}";
        return ComputeJcsSha256(os.str());
    }

    // ------------------------------------------------------------------
    // PlanSyncService Workflow Implementation
    // ------------------------------------------------------------------

    PlanSyncService::PlanSyncService(
        IPlanSyncRepository& repository,
        decisions::RequirementDecisionService& decisionService,
        council::CouncilEngine& councilEngine)
        : repo_(repository)
        , decisionService_(decisionService)
        , councilEngine_(councilEngine)
        , contextSynchronizer_(repository)
    {
    }

    PlanSyncResult<EngineeringRequestRecord> PlanSyncService::InitiateEngineeringRequest(
        EngineeringRequestInput const& input)
    {
        std::lock_guard lock(mutex_);
        PlanSyncResult<EngineeringRequestRecord> res;

        if (!input.projectOpen)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Closed project requires explicit Reopen Project authorization before submitting work.";
            return res;
        }
        if (!input.contributionPersistedConfirmed)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Step 1 requires confirmed UserContribution persistence before creating request context.";
            return res;
        }
        if (input.projectId.empty() || input.contributionId.empty() ||
            input.submissionId.empty() || input.requestText.empty() ||
            input.operationId.empty())
        {
            res.errorCode = "SCHEMA_INVALID";
            res.messageEn = "Engineering request requires project, contribution, submission, operation, and request text.";
            return res;
        }

        if (!input.idempotencyKey.empty())
        {
            if (auto prior = repo_.FindRequestByIdempotency(input.idempotencyKey))
            {
                if (prior->requestContext.requestText != input.requestText ||
                    prior->projectId != input.projectId ||
                    prior->approvedEpoch != input.approvedEpoch)
                {
                    res.errorCode = "IDEMPOTENCY_CONFLICT";
                    res.messageEn = "Idempotency key reused with a different engineering request payload.";
                    return res;
                }
                res.ok = true;
                res.duplicate = true;
                res.value = *prior;
                res.messageEn = "Duplicate engineering request reconciled to existing record.";
                return res;
            }
        }

        std::string const now = UtcTimestampNow();
        EngineeringRequestRecord rec;
        rec.requestId = NewUuid();
        rec.projectId = input.projectId;
        rec.contributionId = input.contributionId;
        rec.submissionId = input.submissionId;
        rec.operationId = input.operationId;
        rec.idempotencyKey = input.idempotencyKey;
        rec.approvedEpoch = input.approvedEpoch;
        rec.currentStep = WorkflowStep::Initiated;
        rec.createdAtUtc = now;
        rec.updatedAtUtc = now;

        rec.requestContext.snapshotId = NewUuid();
        rec.requestContext.requestId = rec.requestId;
        rec.requestContext.projectId = input.projectId;
        rec.requestContext.approvedEpoch = input.approvedEpoch;
        rec.requestContext.requestText = input.requestText;
        rec.requestContext.attachmentDigests = input.attachmentDigests;
        rec.requestContext.createdAtUtc = now;

        auto const digestOpt = ComputeRequestContextDigest(rec.requestContext);
        if (!digestOpt)
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = "Failed to compute canonical request context digest.";
            return res;
        }
        rec.requestContext.contextDigest = *digestOpt;

        std::string err;
        if (!repo_.SaveRequest(rec, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }

        res.ok = true;
        res.value = std::move(rec);
        res.messageEn = "Step 1 complete: EngineeringRequest and immutable context snapshot persisted.";
        return res;
    }

    PlanSyncResult<EngineeringRequestRecord> PlanSyncService::AssignIntakeToAllThree(
        std::string const& requestId,
        std::array<std::string, 3> const& sessionIds)
    {
        std::lock_guard lock(mutex_);
        PlanSyncResult<EngineeringRequestRecord> res;

        auto recOpt = repo_.GetRequest(requestId);
        if (!recOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Engineering request not found.";
            return res;
        }
        EngineeringRequestRecord rec = *recOpt;
        for (std::size_t i = 0; i < 3; ++i)
        {
            if (sessionIds[i].empty())
            {
                res.errorCode = "BLOCKED_MISSING_PARTICIPANT";
                res.messageEn = std::string("All three CLI sessions required; missing session for ") +
                    gateway::CliKey(CliAtIndex(i));
                return res;
            }
        }
        rec.assignedSessionIds = sessionIds;
        rec.updatedAtUtc = UtcTimestampNow();

        std::string err;
        if (!repo_.SaveRequest(rec, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        res.ok = true;
        res.value = std::move(rec);
        res.messageEn = "Identical request and context snapshot assigned to Hermes, Kilo Code, and Claude Code.";
        return res;
    }

    PlanSyncResult<EngineeringRequestRecord> PlanSyncService::SubmitIndependentIntake(
        std::string const& requestId,
        CliIntakeInput const& input)
    {
        std::lock_guard lock(mutex_);
        PlanSyncResult<EngineeringRequestRecord> res;

        auto recOpt = repo_.GetRequest(requestId);
        if (!recOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Engineering request not found.";
            return res;
        }
        EngineeringRequestRecord rec = *recOpt;
        if (rec.intakeDisclosed)
        {
            res.errorCode = "ILLEGAL_STATE";
            res.messageEn = "Intake already finalized and disclosed.";
            return res;
        }
        std::size_t const cIdx = CliIndex(input.cli);
        if (rec.assignedSessionIds[cIdx].empty() || rec.assignedSessionIds[cIdx] != input.sessionId)
        {
            res.errorCode = "AUTHORITY_MISSING";
            res.messageEn = "Intake submission session does not match assigned project session.";
            return res;
        }
        if (input.snapshotId != rec.requestContext.snapshotId ||
            input.contextDigest != rec.requestContext.contextDigest)
        {
            res.errorCode = "EPOCH_MISMATCH";
            res.messageEn = "Intake submission context snapshot or digest does not match request context.";
            return res;
        }
        for (auto const& existing : rec.intakes)
        {
            if (existing.cli == input.cli)
            {
                res.errorCode = "DUPLICATE_IDENTICAL";
                res.messageEn = "Independent intake already recorded for this CLI.";
                return res;
            }
        }

        auto checkListEnglish = [&](std::vector<std::string> const& items) -> bool {
            for (auto const& item : items)
            {
                if (!item.empty() &&
                    !council::CouncilEngine::ValidateCouncilEnglishProse(item, input.allowedTechnicalTokens))
                {
                    return false;
                }
            }
            return true;
        };

        if (!checkListEnglish(input.proposedRequirements) ||
            !checkListEnglish(input.constraints) ||
            !checkListEnglish(input.materialQuestions) ||
            !checkListEnglish(input.assumptions) ||
            !checkListEnglish(input.candidateSteps) ||
            !checkListEnglish(input.acceptanceChecks))
        {
            res.errorCode = "LANGUAGE_ADMISSION_BLOCKED";
            res.messageEn = "Intake analysis failed fail-closed English prose gate.";
            return res;
        }

        CliIntakeRecord intake;
        intake.intakeId = NewUuid();
        intake.requestId = rec.requestId;
        intake.cli = input.cli;
        intake.sessionId = input.sessionId;
        intake.snapshotId = input.snapshotId;
        intake.contextDigest = input.contextDigest;
        intake.proposedRequirements = input.proposedRequirements;
        intake.constraints = input.constraints;
        intake.materialQuestions = input.materialQuestions;
        intake.assumptions = input.assumptions;
        intake.candidateSteps = input.candidateSteps;
        intake.acceptanceChecks = input.acceptanceChecks;
        intake.submittedAtUtc = UtcTimestampNow();

        std::ostringstream os;
        os << "{"
           << "\"cli\":" << JsonQuote(gateway::CliKey(intake.cli)) << ","
           << "\"context_digest\":" << JsonQuote(intake.contextDigest) << ","
           << "\"requirements\":" << SerializeStringArray(intake.proposedRequirements) << ","
           << "\"questions\":" << SerializeStringArray(intake.materialQuestions) << ","
           << "\"steps\":" << SerializeStringArray(intake.candidateSteps)
           << "}";
        intake.intakeDigest = ComputeJcsSha256(os.str()).value_or(std::string{});

        rec.intakes.push_back(std::move(intake));
        rec.updatedAtUtc = UtcTimestampNow();

        std::string err;
        if (!repo_.SaveRequest(rec, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        res.ok = true;
        res.value = std::move(rec);
        res.messageEn = "Independent CLI intake recorded prior to peer disclosure.";
        return res;
    }

    PlanSyncResult<EngineeringRequestRecord> PlanSyncService::FinalizeIntakeAndExtractQuestions(
        std::string const& requestId)
    {
        std::lock_guard lock(mutex_);
        PlanSyncResult<EngineeringRequestRecord> res;

        auto recOpt = repo_.GetRequest(requestId);
        if (!recOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Engineering request not found.";
            return res;
        }
        EngineeringRequestRecord rec = *recOpt;
        if (rec.intakes.size() != 3)
        {
            res.errorCode = "BLOCKED_MISSING_PARTICIPANT";
            res.messageEn = "Step 2 requires independent intake from all three CLIs (hermes, kilo-code, claude-code).";
            return res;
        }

        // Deduplicate & cluster material questions across all 3 CLIs
        std::unordered_map<std::string, std::size_t> qIndexByNorm;
        rec.questions.clear();
        for (auto const& itk : rec.intakes)
        {
            for (auto const& qText : itk.materialQuestions)
            {
                std::string const norm = NormalizeQuestionKey(qText);
                if (norm.empty()) continue;
                auto it = qIndexByNorm.find(norm);
                if (it == qIndexByNorm.end())
                {
                    MaterialQuestionRecord q;
                    q.questionId = NewUuid();
                    q.requestId = rec.requestId;
                    q.questionTextEn = qText;
                    q.raisedByClis.push_back(itk.cli);
                    qIndexByNorm[norm] = rec.questions.size();
                    rec.questions.push_back(std::move(q));
                }
                else
                {
                    auto& existing = rec.questions[it->second];
                    if (std::find(existing.raisedByClis.begin(), existing.raisedByClis.end(), itk.cli) ==
                        existing.raisedByClis.end())
                    {
                        existing.raisedByClis.push_back(itk.cli);
                    }
                }
            }
        }

        rec.intakeDisclosed = true;
        rec.currentStep = rec.questions.empty()
            ? WorkflowStep::QuestionsResolved
            : WorkflowStep::IntakeCollected;
        rec.updatedAtUtc = UtcTimestampNow();

        std::string err;
        if (!repo_.SaveRequest(rec, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        res.ok = true;
        res.value = std::move(rec);
        res.messageEn = "Step 2 complete: all three independent intakes finalized and material questions extracted.";
        return res;
    }

    PlanSyncResult<EngineeringRequestRecord> PlanSyncService::AnswerMaterialQuestion(
        std::string const& requestId,
        std::string const& questionId,
        std::string const& answerContributionId,
        std::string const& answerText,
        bool contributionPersistedConfirmed)
    {
        std::lock_guard lock(mutex_);
        PlanSyncResult<EngineeringRequestRecord> res;

        if (!contributionPersistedConfirmed || answerContributionId.empty() || answerText.empty())
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Question answer requires a confirmed persisted UserContribution.";
            return res;
        }
        auto recOpt = repo_.GetRequest(requestId);
        if (!recOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Engineering request not found.";
            return res;
        }
        EngineeringRequestRecord rec = *recOpt;
        bool found = false;
        for (auto& q : rec.questions)
        {
            if (q.questionId == questionId)
            {
                q.resolved = true;
                q.timedOut = false;
                q.answerContributionId = answerContributionId;
                q.answerText = answerText;
                q.resolvedAtUtc = UtcTimestampNow();
                found = true;
                break;
            }
        }
        if (!found)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Material question ID not found on this request.";
            return res;
        }

        rec.updatedAtUtc = UtcTimestampNow();
        std::string err;
        if (!repo_.SaveRequest(rec, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        res.ok = true;
        res.value = std::move(rec);
        res.messageEn = "Explicit user answer recorded against persisted contribution.";
        return res;
    }

    PlanSyncResult<EngineeringRequestRecord> PlanSyncService::RecordQuestionTimeout(
        std::string const& requestId,
        std::string const& questionId)
    {
        std::lock_guard lock(mutex_);
        PlanSyncResult<EngineeringRequestRecord> res;

        auto recOpt = repo_.GetRequest(requestId);
        if (!recOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Engineering request not found.";
            return res;
        }
        EngineeringRequestRecord rec = *recOpt;
        bool found = false;
        for (auto& q : rec.questions)
        {
            if (q.questionId == questionId)
            {
                // Timeout NEVER resolves a question or counts as user assent!
                q.timedOut = true;
                q.resolved = false;
                found = true;
                break;
            }
        }
        if (!found)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Material question ID not found.";
            return res;
        }
        rec.currentStep = WorkflowStep::Blocked;
        rec.blockedReasonEn = "Material question timed out; silence never counts as assent.";
        rec.updatedAtUtc = UtcTimestampNow();

        std::string err;
        repo_.SaveRequest(rec, err);
        res.ok = true;
        res.value = std::move(rec);
        res.messageEn = "Question timeout recorded; unresolved question remains paused/blocked.";
        return res;
    }

    PlanSyncResult<EngineeringRequestRecord> PlanSyncService::AdvancePastQuestionGate(
        std::string const& requestId)
    {
        std::lock_guard lock(mutex_);
        PlanSyncResult<EngineeringRequestRecord> res;

        auto recOpt = repo_.GetRequest(requestId);
        if (!recOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Engineering request not found.";
            return res;
        }
        EngineeringRequestRecord rec = *recOpt;
        if (!rec.intakeDisclosed)
        {
            res.errorCode = "ILLEGAL_STATE";
            res.messageEn = "Cannot advance question gate before Step 2 intake is finalized.";
            return res;
        }
        for (auto const& q : rec.questions)
        {
            if (!q.resolved || q.answerContributionId.empty())
            {
                res.errorCode = "UNRESOLVED_MATERIAL_QUESTION";
                res.messageEn = "Unresolved material question (" + q.questionTextEn +
                    ") blocks advancement; explicit user answer required.";
                return res;
            }
        }

        rec.currentStep = WorkflowStep::QuestionsResolved;
        rec.blockedReasonEn.clear();
        rec.updatedAtUtc = UtcTimestampNow();

        std::string err;
        if (!repo_.SaveRequest(rec, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        res.ok = true;
        res.value = std::move(rec);
        res.messageEn = "Step 3 complete: all material questions explicitly resolved.";
        return res;
    }

    council::CreateDecisionPointResult PlanSyncService::OpenRequiredCouncilPoint(
        std::string const& requestId,
        council::TriggerClass triggerClass,
        std::string const& normalizedSubject,
        std::string const& questionEn,
        std::vector<std::string> const& affectedAuthorityIds,
        std::string const& baselineContractDigest)
    {
        std::lock_guard lock(mutex_);
        council::CreateDecisionPointResult res;

        auto recOpt = repo_.GetRequest(requestId);
        if (!recOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Engineering request not found.";
            return res;
        }
        EngineeringRequestRecord rec = *recOpt;
        if (rec.currentStep < WorkflowStep::QuestionsResolved ||
            rec.currentStep == WorkflowStep::Blocked)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Cannot open FULL council before Step 3 material questions are resolved.";
            return res;
        }

        council::CreateDecisionPointRequest cReq;
        cReq.projectId = rec.projectId;
        cReq.triggerClass = triggerClass;
        cReq.normalizedSubject = normalizedSubject;
        cReq.questionEn = questionEn;
        cReq.approvedEpoch = rec.approvedEpoch;
        cReq.contextDigest = rec.requestContext.contextDigest;
        cReq.affectedAuthorityIds = affectedAuthorityIds;
        cReq.baselineContractDigest = baselineContractDigest;

        res = councilEngine_.CreateCouncilPoint(cReq);
        if (res.ok && res.point.has_value())
        {
            if (std::find(rec.councilDecisionPointIds.begin(), rec.councilDecisionPointIds.end(),
                          res.point->decisionPointId) == rec.councilDecisionPointIds.end())
            {
                rec.councilDecisionPointIds.push_back(res.point->decisionPointId);
                rec.updatedAtUtc = UtcTimestampNow();
                std::string err;
                repo_.SaveRequest(rec, err);
            }
        }
        return res;
    }

    PlanSyncResult<EngineeringRequestRecord> PlanSyncService::ConfirmCouncilPointsCompleted(
        std::string const& requestId)
    {
        std::lock_guard lock(mutex_);
        PlanSyncResult<EngineeringRequestRecord> res;

        auto recOpt = repo_.GetRequest(requestId);
        if (!recOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Engineering request not found.";
            return res;
        }
        EngineeringRequestRecord rec = *recOpt;
        if (rec.councilDecisionPointIds.empty())
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "New engineering request cannot bypass FULL council decision points.";
            return res;
        }
        for (auto const& dpId : rec.councilDecisionPointIds)
        {
            auto dp = councilEngine_.GetDecisionPoint(dpId);
            if (!dp || !dp->terminal ||
                (dp->terminalOutcome != council::ExternalRoundOutcome::Synthesized &&
                 dp->terminalOutcome != council::ExternalRoundOutcome::Converged))
            {
                res.errorCode = "PRECONDITION_FAILED";
                res.messageEn = "FULL council point (" + dpId + ") has not reached positive Synthesized or Converged completion.";
                return res;
            }
        }

        rec.currentStep = WorkflowStep::CouncilCompleted;
        rec.updatedAtUtc = UtcTimestampNow();
        std::string err;
        if (!repo_.SaveRequest(rec, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        res.ok = true;
        res.value = std::move(rec);
        res.messageEn = "Step 4 complete: all required FULL council decision points completed.";
        return res;
    }

    PlanSyncResult<EngineeringRequestRecord> PlanSyncService::AuthorizePlanAndBuildGraph(
        std::string const& requestId,
        AuthorizePlanInput const& input)
    {
        std::lock_guard lock(mutex_);
        PlanSyncResult<EngineeringRequestRecord> res;

        auto recOpt = repo_.GetRequest(requestId);
        if (!recOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Engineering request not found.";
            return res;
        }
        EngineeringRequestRecord rec = *recOpt;
        if (rec.currentStep < WorkflowStep::CouncilCompleted ||
            rec.currentStep == WorkflowStep::Blocked)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Step 5 requires Step 4 FULL council completion.";
            return res;
        }
        if (input.expectedEpoch != rec.approvedEpoch)
        {
            res.errorCode = "EPOCH_MISMATCH";
            res.messageEn = "Plan authorization epoch does not match request epoch.";
            return res;
        }
        if (input.taskContracts.empty())
        {
            res.errorCode = "SCHEMA_INVALID";
            res.messageEn = "Plan authorization requires at least one TaskContract draft.";
            return res;
        }

        // Enforce controller decision/requirement gate: ASSUMPTION/OPEN strictly blocked!
        auto const gate = decisionService_.EvaluateExecutionGate(
            rec.projectId, input.expectedEpoch,
            input.approvedRequirementIds, input.decisionIds, true);
        if (!gate.authorized)
        {
            res.errorCode = gate.errorCode;
            res.messageEn = gate.reasonEn;
            return res;
        }

        auto wrCreate = decisionService_.CreateWorkRequest(
            rec.projectId, rec.contributionId, rec.operationId,
            rec.approvedEpoch, rec.requestContext.contextDigest,
            input.workScopeNormalized, input.approvedRequirementIds,
            input.decisionIds, input.workRequestIdempotencyKey);
        if (!wrCreate.ok || !wrCreate.value.has_value())
        {
            res.errorCode = wrCreate.errorCode;
            res.messageEn = wrCreate.messageEn;
            return res;
        }

        auto wrAuth = decisionService_.AuthorizeWorkRequest(
            wrCreate.value->workRequestId, input.expectedEpoch,
            input.authorizationCommandId, input.policyCheck);
        if (!wrAuth.ok || !wrAuth.value.has_value())
        {
            res.errorCode = wrAuth.errorCode;
            res.messageEn = wrAuth.messageEn;
            return res;
        }

        std::uint64_t const nextGraphRev = rec.graphRevision.has_value()
            ? (rec.graphRevision->graphRevision + 1)
            : 1;

        GraphRevisionRecord graph;
        graph.graphId = NewUuid();
        graph.projectId = rec.projectId;
        graph.requestId = rec.requestId;
        graph.approvedEpoch = rec.approvedEpoch;
        graph.graphRevision = nextGraphRev;
        graph.planningSnapshotDigest = rec.requestContext.contextDigest;
        graph.createdAtUtc = UtcTimestampNow();

        for (auto const& tcIn : input.taskContracts)
        {
            if (tcIn.requirementIds.empty() || tcIn.decisionIds.empty() || tcIn.acceptanceOracles.empty())
            {
                res.errorCode = "SCHEMA_INVALID";
                res.messageEn = "Every proof-carrying TaskContract must cite requirement IDs, decision IDs, and acceptance oracles.";
                return res;
            }
            auto const tcGate = decisionService_.EvaluateExecutionGate(
                rec.projectId, input.expectedEpoch, tcIn.requirementIds, tcIn.decisionIds, true);
            if (!tcGate.authorized)
            {
                res.errorCode = tcGate.errorCode;
                res.messageEn = tcGate.reasonEn;
                return res;
            }

            TaskContractDraft draft;
            draft.taskId = NewUuid();
            draft.projectId = rec.projectId;
            draft.approvedEpoch = rec.approvedEpoch;
            draft.graphRevision = nextGraphRev;
            draft.planningSnapshotDigest = rec.requestContext.contextDigest;
            draft.titleEn = tcIn.titleEn;
            draft.scopeEn = tcIn.scopeEn;
            draft.assignedCli = tcIn.assignedCli;
            draft.requirementIds = tcIn.requirementIds;
            draft.decisionIds = tcIn.decisionIds;
            draft.dependencyTaskIds = tcIn.dependencyTaskIds;
            draft.acceptanceOracles = tcIn.acceptanceOracles;

            auto const dig = ComputeTaskContractDigest(draft);
            if (!dig)
            {
                res.errorCode = "INTERNAL_ERROR";
                res.messageEn = "Failed to compute TaskContract canonical digest.";
                return res;
            }
            draft.contractDigest = *dig;
            graph.taskContracts.push_back(std::move(draft));
        }

        auto const graphDig = ComputeGraphDigest(graph);
        if (!graphDig)
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = "Failed to compute GraphRevision canonical digest.";
            return res;
        }
        graph.graphDigest = *graphDig;

        rec.workRequestId = wrAuth.value->workRequestId;
        rec.graphRevision = std::move(graph);
        rec.currentStep = WorkflowStep::PlanAuthorized;
        rec.updatedAtUtc = UtcTimestampNow();

        std::string err;
        if (!repo_.SaveRequest(rec, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        res.ok = true;
        res.value = std::move(rec);
        res.messageEn = "Step 5 complete: WorkRequest authorized and proof-carrying GraphRevision constructed.";
        return res;
    }

    PlanSyncResult<SynchronizationBarrierRecord> PlanSyncService::OpenPlanSyncBarrier(
        std::string const& requestId,
        std::array<std::string, 3> const& sessionIds)
    {
        std::lock_guard lock(mutex_);
        PlanSyncResult<SynchronizationBarrierRecord> res;

        auto recOpt = repo_.GetRequest(requestId);
        if (!recOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Engineering request not found.";
            return res;
        }
        EngineeringRequestRecord rec = *recOpt;
        if (rec.currentStep < WorkflowStep::PlanAuthorized || !rec.graphRevision.has_value())
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Step 6 requires Step 5 authorized plan and GraphRevision.";
            return res;
        }
        for (std::size_t i = 0; i < 3; ++i)
        {
            if (sessionIds[i].empty())
            {
                res.errorCode = "BLOCKED_MISSING_PARTICIPANT";
                res.messageEn = "All three CLI session IDs are required to open the plan synchronization barrier.";
                return res;
            }
        }

        // Build non-cyclic PlanContextSnapshot referencing finalized GraphRevision & TaskContracts.
        PlanContextSnapshot snap;
        snap.snapshotId = NewUuid();
        snap.projectId = rec.projectId;
        snap.requestId = rec.requestId;
        snap.approvedEpoch = rec.approvedEpoch;
        snap.graphRevision = rec.graphRevision->graphRevision;
        snap.graphDigest = rec.graphRevision->graphDigest;
        snap.createdAtUtc = UtcTimestampNow();

        std::unordered_set<std::string> reqSet;
        std::unordered_set<std::string> decSet;
        for (auto const& tc : rec.graphRevision->taskContracts)
        {
            snap.taskContractDigests.push_back(tc.contractDigest);
            for (auto const& rid : tc.requirementIds) reqSet.insert(rid);
            for (auto const& did : tc.decisionIds) decSet.insert(did);
        }
        snap.requirementIds.assign(reqSet.begin(), reqSet.end());
        snap.decisionIds.assign(decSet.begin(), decSet.end());

        auto const registration = contextSynchronizer_.RegisterSnapshot(std::move(snap));
        if (!registration.ok || !registration.value.has_value())
        {
            res.errorCode = registration.errorCode.empty() ? "INTERNAL_ERROR" : registration.errorCode;
            res.messageEn = registration.messageEn.empty()
                ? "Failed to register the distributed execution PlanContextSnapshot."
                : registration.messageEn;
            return res;
        }
        PlanContextSnapshot const registeredSnapshot = *registration.value;

        std::string const now = UtcTimestampNow();
        SynchronizationBarrierRecord barrier;
        barrier.barrierId = NewUuid();
        barrier.projectId = rec.projectId;
        barrier.requestId = rec.requestId;
        barrier.approvedEpoch = rec.approvedEpoch;
        barrier.graphRevision = rec.graphRevision->graphRevision;
        // The plan digest identifies the authorized GraphRevision; the snapshot
        // digest identifies the frozen context. Both are bound into every
        // application nonce, so a receipt from another plan cannot be replayed.
        barrier.planDigest = rec.graphRevision->graphDigest;
        barrier.snapshotDigest = registeredSnapshot.contextDigest;
        barrier.contextSnapshotId = registeredSnapshot.snapshotId;
        barrier.contextDigest = registeredSnapshot.contextDigest;
        barrier.state = BarrierState::Waiting;
        barrier.createdAtUtc = now;
        barrier.updatedAtUtc = now;

        for (std::size_t i = 0; i < 3; ++i)
        {
            barrier.participants[i].cli = CliAtIndex(i);
            barrier.participants[i].sessionId = sessionIds[i];
            barrier.participants[i].verified = false;
        }

        rec.executionPlanSnapshot = registeredSnapshot;
        rec.activeBarrierId = barrier.barrierId;
        rec.updatedAtUtc = now;

        std::string err;
        if (!repo_.SaveBarrier(barrier, err) || !repo_.SaveRequest(rec, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        res.ok = true;
        res.value = std::move(barrier);
        res.messageEn = "All-three Plan Synchronization Barrier opened in WAITING state.";
        return res;
    }

    PlanSyncResult<SynchronizationBarrierRecord> PlanSyncService::RecordPlanApplication(
        PlanApplicationReceipt const& receipt)
    {
        std::lock_guard lock(mutex_);
        PlanSyncResult<SynchronizationBarrierRecord> res;

        auto barrierOpt = repo_.GetBarrier(receipt.barrierId);
        if (!barrierOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Synchronization barrier not found.";
            return res;
        }
        SynchronizationBarrierRecord barrier = *barrierOpt;

        if (barrier.state == BarrierState::Invalidated)
        {
            res.errorCode = "AUTHORITY_STALE";
            res.messageEn = "Synchronization barrier has been invalidated; open a fresh barrier.";
            return res;
        }
        if (barrier.state == BarrierState::Released)
        {
            res.ok = true;
            res.duplicate = true;
            res.value = barrier;
            res.messageEn = "Synchronization barrier already released.";
            return res;
        }

        std::size_t const idx = CliIndex(receipt.cli);
        auto& slot = barrier.participants[idx];
        if (receipt.sessionId.empty() || receipt.sessionId != slot.sessionId)
        {
            slot.verified = false;
            slot.failureReasonEn = "Plan application receipt session ID does not match barrier participant.";
            barrier.updatedAtUtc = UtcTimestampNow();
            std::string err;
            repo_.SaveBarrier(barrier, err);
            res.errorCode = "SESSION_MISMATCH";
            res.messageEn = slot.failureReasonEn;
            res.value = barrier;
            return res;
        }

        // Transport ACK or prose "understood" NEVER satisfies the barrier!
        if (receipt.isTransportAckOnly || receipt.proseOnlyUnderstood)
        {
            slot.verified = false;
            slot.failureReasonEn = "Transport ACK or prose acknowledgement cannot satisfy plan application barrier.";
            barrier.updatedAtUtc = UtcTimestampNow();
            std::string err;
            repo_.SaveBarrier(barrier, err);
            res.errorCode = "ACK_ONLY_REJECTED";
            res.messageEn = slot.failureReasonEn;
            res.value = barrier;
            return res;
        }

        if (!receipt.missingOrRejectedRefs.empty())
        {
            slot.verified = false;
            slot.failureReasonEn = "CLI reported missing or rejected plan references.";
            barrier.state = BarrierState::Blocked;
            barrier.failureReasonEn = slot.failureReasonEn;
            barrier.updatedAtUtc = UtcTimestampNow();
            std::string err;
            repo_.SaveBarrier(barrier, err);
            res.errorCode = "MISSING_PLAN_REFERENCES";
            res.messageEn = slot.failureReasonEn;
            res.value = barrier;
            return res;
        }

        if (receipt.approvedEpoch != barrier.approvedEpoch ||
            receipt.graphRevision != barrier.graphRevision ||
            receipt.contextDigest != barrier.contextDigest)
        {
            slot.verified = false;
            slot.failureReasonEn = "Plan application receipt has stale or mismatched epoch, graph revision, or context digest.";
            barrier.updatedAtUtc = UtcTimestampNow();
            std::string err;
            repo_.SaveBarrier(barrier, err);
            res.errorCode = "STALE_OR_MISMATCHED_RECEIPT";
            res.messageEn = slot.failureReasonEn;
            res.value = barrier;
            return res;
        }

        slot.approvedEpoch = receipt.approvedEpoch;
        slot.graphRevision = receipt.graphRevision;
        slot.contextDigest = receipt.contextDigest;
        slot.receiptId = receipt.receiptId.empty() ? NewUuid() : receipt.receiptId;
        slot.verified = true;
        slot.failureReasonEn.clear();
        slot.appliedAtUtc = receipt.appliedAtUtc.empty() ? UtcTimestampNow() : receipt.appliedAtUtc;

        // Persist the Context Synchronizer's owning application record. The evidence basis
        // is exactly what this path observed: a controller-invoked headless turn reported
        // success, the receipt fields were verified to echo the barrier, and no CLI output
        // was parsed into application references. Never claim more than that.
        ContextApplicationRequest contextRequest;
        contextRequest.barrierId = barrier.barrierId;
        contextRequest.snapshotId = barrier.contextSnapshotId;
        contextRequest.projectId = barrier.projectId;
        contextRequest.approvedEpoch = receipt.approvedEpoch;
        contextRequest.contextDigest = receipt.contextDigest;
        contextRequest.cliKey = gateway::CliKey(receipt.cli);
        contextRequest.sessionId = receipt.sessionId;
        contextRequest.envelopeId = slot.receiptId;
        contextRequest.observationMethod =
            "controller-invoked headless turn succeeded; receipt fields echoed from the barrier; "
            "no parsed CLI application references";
        contextRequest.appliedAtUtc = slot.appliedAtUtc;
        auto const contextResult = contextSynchronizer_.RecordApplication(contextRequest);
        if (!contextResult.ok)
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = "Verified plan application could not be recorded as a context application: " +
                contextResult.messageEn;
            return res;
        }

        bool const allThreeVerified =
            barrier.participants[0].verified &&
            barrier.participants[1].verified &&
            barrier.participants[2].verified;

        if (allThreeVerified)
        {
            barrier.state = BarrierState::Released;
            barrier.failureReasonEn.clear();

            if (auto reqOpt = repo_.GetRequest(barrier.requestId))
            {
                EngineeringRequestRecord req = *reqOpt;
                req.currentStep = WorkflowStep::BarrierSynchronized;
                req.updatedAtUtc = UtcTimestampNow();
                std::string err;
                repo_.SaveRequest(req, err);
            }
        }
        barrier.updatedAtUtc = UtcTimestampNow();

        std::string err;
        if (!repo_.SaveBarrier(barrier, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }

        res.ok = true;
        res.value = std::move(barrier);
        res.messageEn = allThreeVerified
            ? "All three CLIs verified exact plan application; synchronization barrier released."
            : "Plan application record verified; waiting on remaining CLI participants.";
        return res;
    }

    ContextResult<ApplicationNonce> PlanSyncService::IssuePlanApplicationNonce(
        std::string const& barrierId, gateway::Cli cli)
    {
        std::lock_guard lock(mutex_);
        ContextResult<ApplicationNonce> res;

        auto const barrierOpt = repo_.GetBarrier(barrierId);
        if (!barrierOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Synchronization barrier not found.";
            return res;
        }
        SynchronizationBarrierRecord const& barrier = *barrierOpt;
        if (barrier.state == BarrierState::Invalidated ||
            barrier.state == BarrierState::Released ||
            barrier.state == BarrierState::Blocked)
        {
            res.errorCode = "BARRIER_NOT_OPEN";
            res.messageEn = "Synchronization barrier is not open; no application nonce is issued.";
            return res;
        }
        auto const& slot = barrier.participants[CliIndex(cli)];
        if (slot.sessionId.empty())
        {
            res.errorCode = "SESSION_MISMATCH";
            res.messageEn = "The barrier participant has no session identity; no nonce is issued.";
            return res;
        }

        ApplicationNonceRequest request;
        request.barrierId = barrier.barrierId;
        request.projectId = barrier.projectId;
        request.requestId = barrier.requestId;
        request.cliKey = gateway::CliKey(cli);
        request.sessionId = slot.sessionId;
        request.approvedEpoch = barrier.approvedEpoch;
        request.graphRevision = barrier.graphRevision;
        request.planDigest = barrier.planDigest;
        request.contextDigest = barrier.contextDigest;
        request.snapshotDigest = barrier.snapshotDigest;
        return contextSynchronizer_.IssueApplicationNonce(request);
    }

    PlanSyncService::PlanApplicationSubmissionResult PlanSyncService::SubmitPlanApplicationEvidence(
        std::string const& barrierId,
        gateway::Cli cli,
        std::string const& sessionId,
        bool turnSucceeded,
        PlanApplicationEcho const& echo,
        std::string const& expectedNonce,
        std::string const& appliedAtUtc)
    {
        std::lock_guard lock(mutex_);
        PlanApplicationSubmissionResult out;

        auto const barrierOpt = repo_.GetBarrier(barrierId);
        if (!barrierOpt)
        {
            out.errorCode = "PRECONDITION_FAILED";
            out.reasonEn = "Synchronization barrier not found.";
            return out;
        }
        SynchronizationBarrierRecord barrier = *barrierOpt;
        auto& slot = barrier.participants[CliIndex(cli)];

        if (sessionId.empty() || sessionId != slot.sessionId)
        {
            out.errorCode = "SESSION_MISMATCH";
            out.reasonEn = "Plan application session does not match the barrier participant.";
            return out;
        }
        if (barrier.state == BarrierState::Invalidated ||
            barrier.state == BarrierState::Released ||
            barrier.state == BarrierState::Blocked)
        {
            out.errorCode = "BARRIER_NOT_OPEN";
            out.reasonEn = "Synchronization barrier is not open; application evidence is not accepted.";
            return out;
        }

        PlanApplicationEvidenceSubmission submission;
        submission.expectedNonce = expectedNonce;
        submission.barrierId = barrier.barrierId;
        submission.projectId = barrier.projectId;
        submission.requestId = barrier.requestId;
        submission.cliKey = gateway::CliKey(cli);
        submission.sessionId = sessionId;
        submission.approvedEpoch = barrier.approvedEpoch;
        submission.graphRevision = barrier.graphRevision;
        submission.planDigest = barrier.planDigest;
        submission.contextDigest = barrier.contextDigest;
        submission.snapshotDigest = barrier.snapshotDigest;
        submission.turnSucceeded = turnSucceeded;
        submission.echo = echo;
        submission.appliedAtUtc = appliedAtUtc;

        auto const outcome = contextSynchronizer_.VerifyAndConsumeApplicationEvidence(submission);
        out.ok = outcome.ok;
        out.applied = outcome.applied;
        out.duplicate = outcome.duplicate;
        out.replayed = outcome.replayed;
        out.ackOnly = outcome.ackOnly;
        out.errorCode = outcome.errorCode;
        out.reasonEn = outcome.reasonEn;
        out.receiptId = outcome.receiptId;
        out.receiptState = outcome.receiptState;
        out.evidenceDigest = outcome.evidenceDigest;
        out.observationMethod = outcome.observationMethod;

        if (outcome.applied)
        {
            slot.approvedEpoch = barrier.approvedEpoch;
            slot.graphRevision = barrier.graphRevision;
            slot.contextDigest = barrier.contextDigest;
            slot.receiptId = out.receiptId;
            slot.verified = true;
            slot.failureReasonEn.clear();
            slot.appliedAtUtc = appliedAtUtc.empty() ? UtcTimestampNow() : appliedAtUtc;

            // The Context Synchronizer owns this application record. Its basis is
            // exactly what the verification observed; it is never restated as more.
            ContextApplicationRequest contextRequest;
            contextRequest.barrierId = barrier.barrierId;
            contextRequest.snapshotId = barrier.contextSnapshotId;
            contextRequest.projectId = barrier.projectId;
            contextRequest.approvedEpoch = barrier.approvedEpoch;
            contextRequest.contextDigest = barrier.contextDigest;
            contextRequest.cliKey = gateway::CliKey(cli);
            contextRequest.sessionId = sessionId;
            contextRequest.envelopeId = out.receiptId;
            contextRequest.observationMethod = out.observationMethod;
            contextRequest.appliedAtUtc = slot.appliedAtUtc;
            auto const contextResult = contextSynchronizer_.RecordApplication(contextRequest);
            if (!contextResult.ok)
            {
                slot.verified = false;
                out.ok = false;
                out.applied = false;
                out.errorCode = "INTERNAL_ERROR";
                out.reasonEn =
                    "Verified plan application could not be recorded as a context application: " +
                    contextResult.messageEn;
            }
        }
        else
        {
            slot.verified = false;
            slot.failureReasonEn = outcome.reasonEn;
            if (!outcome.ackOnly)
            {
                barrier.state = BarrierState::Blocked;
                barrier.failureReasonEn = outcome.reasonEn;
            }
        }

        // Release only for three current controller-issued APPLIED receipts that
        // match the whole barrier baseline. ACK_ONLY or BLOCKED evidence never does.
        ApplicationBarrierBaseline baseline;
        baseline.barrierId = barrier.barrierId;
        baseline.approvedEpoch = barrier.approvedEpoch;
        baseline.graphRevision = barrier.graphRevision;
        baseline.planDigest = barrier.planDigest;
        baseline.contextDigest = barrier.contextDigest;
        baseline.snapshotDigest = barrier.snapshotDigest;
        for (std::size_t i = 0; i < 3; ++i)
            baseline.sessionIds[i] = barrier.participants[i].sessionId;

        auto const receiptQuery = contextSynchronizer_.QueryApplicationBarrier(baseline);
        if (receiptQuery.queried && receiptQuery.allApplied)
        {
            barrier.state = BarrierState::Released;
            barrier.failureReasonEn.clear();
            if (auto reqOpt = repo_.GetRequest(barrier.requestId))
            {
                EngineeringRequestRecord req = *reqOpt;
                req.currentStep = WorkflowStep::BarrierSynchronized;
                req.updatedAtUtc = UtcTimestampNow();
                std::string err;
                repo_.SaveRequest(req, err);
            }
        }

        barrier.updatedAtUtc = UtcTimestampNow();
        std::string err;
        if (!repo_.SaveBarrier(barrier, err) && out.reasonEn.empty())
            out.reasonEn = err;
        return out;
    }

    LeaseReadinessResult PlanSyncService::EvaluateReadinessForTaskLeases(std::string const& requestId) const
    {
        std::lock_guard lock(mutex_);
        LeaseReadinessResult out;

        auto reqOpt = repo_.GetRequest(requestId);
        if (!reqOpt)
        {
            out.errorCode = "PRECONDITION_FAILED";
            out.reasonEn = "Engineering request not found.";
            return out;
        }
        EngineeringRequestRecord const& req = *reqOpt;
        if (req.currentStep < WorkflowStep::PlanAuthorized ||
            !req.graphRevision.has_value() ||
            !req.executionPlanSnapshot.has_value() ||
            req.activeBarrierId.empty())
        {
            out.errorCode = "PRECONDITION_FAILED";
            out.reasonEn = "Plan synchronization barrier has not been opened.";
            return out;
        }

        auto barrierOpt = repo_.GetBarrier(req.activeBarrierId);
        if (!barrierOpt)
        {
            out.errorCode = "PRECONDITION_FAILED";
            out.reasonEn = "Active synchronization barrier record not found.";
            return out;
        }
        SynchronizationBarrierRecord const& b = *barrierOpt;
        out.barrierState = b.state;

        if (b.state == BarrierState::Invalidated || b.state == BarrierState::Blocked)
        {
            out.errorCode = "BARRIER_NOT_SATISFIED";
            out.reasonEn = b.failureReasonEn.empty()
                ? "Synchronization barrier is invalidated or blocked."
                : b.failureReasonEn;
            return out;
        }

        if (b.approvedEpoch != req.approvedEpoch ||
            b.graphRevision != req.graphRevision->graphRevision ||
            b.contextDigest != req.executionPlanSnapshot->contextDigest ||
            (!b.planDigest.empty() && b.planDigest != req.graphRevision->graphDigest))
        {
            out.errorCode = "STALE_BARRIER";
            out.reasonEn = "Barrier baseline no longer matches current approved epoch, graph revision, plan digest, or context digest.";
            return out;
        }

        for (auto const& p : b.participants)
        {
            if (!p.verified ||
                p.approvedEpoch != b.approvedEpoch ||
                p.graphRevision != b.graphRevision ||
                p.contextDigest != b.contextDigest)
            {
                out.pendingOrMismatchedClis.push_back(p.cli);
            }
        }
        if (!out.pendingOrMismatchedClis.empty() ||
            (b.state != BarrierState::Satisfied && b.state != BarrierState::Released))
        {
            out.errorCode = "BARRIER_WAITING";
            out.reasonEn = "All-three plan synchronization barrier incomplete; dependent task leases withheld.";
            return out;
        }

        // Re-verify execution gate over all TaskContracts so quarantined/superseded decisions block leases.
        for (auto const& tc : req.graphRevision->taskContracts)
        {
            auto const gate = decisionService_.EvaluateExecutionGate(
                req.projectId, req.approvedEpoch, tc.requirementIds, tc.decisionIds, true);
            if (!gate.authorized)
            {
                out.errorCode = gate.errorCode;
                out.reasonEn = gate.reasonEn;
                return out;
            }
        }

        // Require the owning Context Synchronizer barrier as well: the barrier record above
        // is this service's projection, while the APPLIED applications are the owning
        // records. A missing or stale owning record withholds dependent leases.
        auto const contextBarrier = contextSynchronizer_.EvaluateBarrier(
            req.projectId, req.approvedEpoch, req.executionPlanSnapshot->contextDigest);
        if (!contextBarrier.queried)
        {
            out.errorCode = "CONTEXT_BARRIER_UNKNOWN";
            out.reasonEn = "Owning context barrier could not be evaluated: " + contextBarrier.reasonEn;
            return out;
        }
        if (!contextBarrier.allApplied)
        {
            out.errorCode = "BARRIER_NOT_SATISFIED";
            out.reasonEn = "Owning context barrier is not satisfied: " + contextBarrier.reasonEn;
            return out;
        }

        // Nonce-bound evidence. Once any application receipt has been recorded for
        // this barrier, dependent leases require three current controller-issued
        // APPLIED receipts (one per CLI) matching the whole baseline. A barrier
        // with no receipts is the legacy projection path used by older callers;
        // the production workflow always issues a nonce before invoking a CLI.
        ApplicationBarrierBaseline baseline;
        baseline.barrierId = b.barrierId;
        baseline.approvedEpoch = b.approvedEpoch;
        baseline.graphRevision = b.graphRevision;
        baseline.planDigest = b.planDigest;
        baseline.contextDigest = b.contextDigest;
        baseline.snapshotDigest = b.snapshotDigest;
        for (std::size_t i = 0; i < 3; ++i) baseline.sessionIds[i] = b.participants[i].sessionId;

        auto const receipts = contextSynchronizer_.QueryApplicationBarrier(baseline);
        if (!receipts.queried)
        {
            out.errorCode = "APPLICATION_RECEIPTS_UNKNOWN";
            out.reasonEn = "Nonce-bound plan application receipts could not be evaluated: " + receipts.reasonEn;
            return out;
        }
        if (receipts.receiptCount > 0 && !receipts.allApplied)
        {
            out.errorCode = "BARRIER_NOT_SATISFIED";
            out.reasonEn = "Nonce-bound plan application receipts are incomplete: " + receipts.reasonEn;
            return out;
        }

        out.readyForTaskLeases = true;
        out.reasonEn = "All three CLIs synchronized on exact approvedEpoch and contextDigest; ready for task leases.";
        return out;
    }

    PlanSyncResult<SynchronizationBarrierRecord> PlanSyncService::InvalidateForEpochOrPlanChange(
        std::string const& requestId,
        std::string const& reasonEn)
    {
        std::lock_guard lock(mutex_);
        PlanSyncResult<SynchronizationBarrierRecord> res;

        auto reqOpt = repo_.GetRequest(requestId);
        if (!reqOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Engineering request not found.";
            return res;
        }
        EngineeringRequestRecord req = *reqOpt;
        if (req.activeBarrierId.empty())
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "No active barrier to invalidate.";
            return res;
        }
        auto barrierOpt = repo_.GetBarrier(req.activeBarrierId);
        if (!barrierOpt)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Active barrier record not found.";
            return res;
        }
        SynchronizationBarrierRecord barrier = *barrierOpt;
        barrier.state = BarrierState::Invalidated;
        barrier.failureReasonEn = reasonEn.empty() ? "Plan or project epoch changed; fresh all-three barrier required." : reasonEn;
        barrier.updatedAtUtc = UtcTimestampNow();

        req.currentStep = WorkflowStep::Blocked;
        req.blockedReasonEn = barrier.failureReasonEn;
        req.updatedAtUtc = UtcTimestampNow();

        std::string err;
        if (!repo_.SaveBarrier(barrier, err) || !repo_.SaveRequest(req, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }

        // The owning context records go STALE with the barrier, in the same call, so a
        // query cannot observe an invalidated barrier next to apparently APPLIED context.
        auto const invalidation = contextSynchronizer_.InvalidateForEpochOrPlanChange(
            req.projectId, req.approvedEpoch, barrier.failureReasonEn);
        if (!invalidation.ok)
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = "Barrier was invalidated but its context records could not be: " + invalidation.errorEn;
            return res;
        }

        res.ok = true;
        res.value = std::move(barrier);
        res.messageEn = "Synchronization barrier invalidated; task leases withheld until re-synchronized.";
        return res;
    }

    std::optional<EngineeringRequestRecord> PlanSyncService::GetRequest(std::string const& requestId) const
    {
        return repo_.GetRequest(requestId);
    }

    std::optional<SynchronizationBarrierRecord> PlanSyncService::GetBarrier(std::string const& barrierId) const
    {
        return repo_.GetBarrier(barrierId);
    }
}
