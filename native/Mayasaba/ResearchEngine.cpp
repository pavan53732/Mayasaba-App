#include "ResearchEngine.h"

#include "ValidationRepairEngine.h"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <exception>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mayasaba::research
{
    namespace
    {
        namespace validation = mayasaba::validation;

        constexpr std::string_view kOpenSentinel = "MAYASABA_RESEARCH_V1";
        constexpr std::string_view kCloseSentinel = "END_MAYASABA_RESEARCH_V1";
        constexpr std::string_view kClaimPrefix = "CLAIM:";
        constexpr std::string_view kSourcePrefix = "SOURCE:";
        constexpr std::string_view kUnavailablePrefix = "MAYASABA_RESEARCH_UNAVAILABLE:";
        constexpr std::string_view kFieldSeparator = " | ";

        bool IsAsciiSpace(char c)
        {
            return c == ' ' || c == '\t' || c == '\r' || c == '\n';
        }

        std::string TrimAscii(std::string_view text)
        {
            std::size_t begin = 0;
            std::size_t end = text.size();
            while (begin < end && IsAsciiSpace(text[begin])) ++begin;
            while (end > begin && IsAsciiSpace(text[end - 1])) --end;
            return std::string(text.substr(begin, end - begin));
        }

        bool StartsWith(std::string_view text, std::string_view prefix)
        {
            return text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
        }

        bool IsLowercaseSha256(std::string_view value)
        {
            if (value.size() != 64) return false;
            for (char c : value)
                if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
            return true;
        }

        // Every non-empty line, trimmed. The grammar is defined over these.
        std::vector<std::string> NonEmptyLines(std::string const& output)
        {
            std::vector<std::string> lines;
            std::size_t start = 0;
            while (start <= output.size())
            {
                std::size_t const newline = output.find('\n', start);
                std::string line = TrimAscii(std::string_view(output).substr(
                    start, newline == std::string::npos ? std::string::npos : newline - start));
                if (!line.empty()) lines.push_back(std::move(line));
                if (newline == std::string::npos) break;
                start = newline + 1;
            }
            return lines;
        }

        // Exactly five ' | ' separated fields after the prefix. A field that
        // itself contains the separator makes the count exceed five and is
        // rejected by the caller.
        std::vector<std::string> SplitFields(std::string_view body)
        {
            std::vector<std::string> fields;
            std::size_t start = 0;
            while (true)
            {
                std::size_t const separator = body.find(kFieldSeparator, start);
                if (separator == std::string_view::npos)
                {
                    fields.push_back(TrimAscii(body.substr(start)));
                    break;
                }
                fields.push_back(TrimAscii(body.substr(start, separator - start)));
                start = separator + kFieldSeparator.size();
            }
            return fields;
        }

        bool EnglishGate(std::string const& text, std::string& diagnosticEn)
        {
            return validation::ValidationRepairEngine::CheckEnglishProseOnly(text, {}, diagnosticEn);
        }

        std::string UtcTimestampNow()
        {
            std::time_t const now = std::time(nullptr);
            std::tm utc{};
#ifdef _WIN32
            gmtime_s(&utc, &now);
#else
            gmtime_r(&now, &utc);
#endif
            char buffer[32]{};
            std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc);
            return buffer;
        }

        ResearchParseResult Reject(std::string diagnosticEn)
        {
            ResearchParseResult result;
            result.diagnosticEn = std::move(diagnosticEn);
            return result;
        }
    }

    ResearchParseResult ParseResearchOutput(std::string_view cliKey, std::string const& output)
    {
        if (output.size() > kMaxResearchOutputBytes)
            return Reject("The research output is " + std::to_string(output.size()) +
                          " bytes, which exceeds the " + std::to_string(kMaxResearchOutputBytes) +
                          "-byte bound.");

        std::vector<std::string> const lines = NonEmptyLines(output);
        if (lines.empty()) return Reject("The research output is empty.");

        // Unavailable answer: exactly one line, and nothing else.
        if (StartsWith(lines.front(), kUnavailablePrefix))
        {
            if (lines.size() != 1)
                return Reject("An unavailable answer must be exactly one line; "
                              "no other line may accompany it.");
            std::string const reason = TrimAscii(
                std::string_view(lines.front()).substr(kUnavailablePrefix.size()));
            std::string gateDiagnostic;
            if (!EnglishGate(reason, gateDiagnostic))
            {
                ResearchParseResult result = Reject(gateDiagnostic);
                result.unavailable = true;
                result.unavailableReasonEn = reason;
                return result;
            }
            ResearchParseResult result;
            result.unavailable = true;
            result.unavailableReasonEn = reason;
            return result;
        }

        if (lines.front() != kOpenSentinel)
            return Reject("The first non-empty line is not the MAYASABA_RESEARCH_V1 sentinel.");
        if (lines.back() != kCloseSentinel)
            return Reject("The last non-empty line is not the END_MAYASABA_RESEARCH_V1 sentinel.");

        std::string claim;
        bool haveClaim = false;
        std::vector<ResearchSourceCitation> parsedSources;

        for (std::size_t i = 1; i + 1 < lines.size(); ++i)
        {
            std::string const& line = lines[i];
            if (line == kOpenSentinel || line == kCloseSentinel)
                return Reject("A research sentinel appears inside the block.");

            if (StartsWith(line, kClaimPrefix))
            {
                if (haveClaim)
                    return Reject("The research block contains more than one CLAIM line.");
                if (!StartsWith(line, "CLAIM: "))
                    return Reject("The CLAIM line is malformed; it must read 'CLAIM: <text>'.");
                claim = line.substr(kClaimPrefix.size() + 1);
                if (claim.empty()) return Reject("The CLAIM line is empty.");
                if (claim.size() > kMaxResearchClaimBytes)
                    return Reject("The CLAIM exceeds " + std::to_string(kMaxResearchClaimBytes) + " bytes.");
                haveClaim = true;
                continue;
            }

            if (StartsWith(line, kSourcePrefix))
            {
                if (!StartsWith(line, "SOURCE: "))
                    return Reject("The SOURCE line is malformed; it must read 'SOURCE: <five fields>'.");
                if (parsedSources.size() >= kMaxResearchSources)
                    return Reject("The research block contains more than " +
                                  std::to_string(kMaxResearchSources) + " SOURCE lines.");
                std::vector<std::string> const fields =
                    SplitFields(std::string_view(line).substr(kSourcePrefix.size() + 1));
                if (fields.size() != 5)
                    return Reject("A SOURCE line has " + std::to_string(fields.size()) +
                                  " field(s); exactly five are required: origin | title | path-or-url | "
                                  "sha256-or-dash | accessed-utc-or-dash.");

                ResearchSourceCitation citation;
                citation.origin = fields[0];
                citation.title = fields[1];
                citation.pathOrUrl = fields[2];
                if (citation.origin.empty()) return Reject("A SOURCE origin is empty.");
                if (citation.title.empty()) return Reject("A SOURCE title is empty.");
                if (citation.title.size() > kMaxResearchSourceTitleBytes)
                    return Reject("A SOURCE title exceeds " +
                                  std::to_string(kMaxResearchSourceTitleBytes) + " bytes.");
                if (citation.pathOrUrl.empty()) return Reject("A SOURCE path or URL is empty.");
                if (citation.pathOrUrl.size() > kMaxResearchSourcePathBytes)
                    return Reject("A SOURCE path or URL exceeds " +
                                  std::to_string(kMaxResearchSourcePathBytes) + " bytes.");
                if (fields[3] != "-")
                {
                    if (!IsLowercaseSha256(fields[3]))
                        return Reject("A SOURCE sha256 is neither '-' nor exactly 64 lowercase "
                                      "hexadecimal characters.");
                    citation.sha256 = fields[3];
                }
                if (fields[4] != "-") citation.accessedAtUtc = fields[4];
                // No fetch was observed by this slice, so no citation is
                // verified. A reported hash is attribution only.
                citation.verified = false;
                parsedSources.push_back(std::move(citation));
                continue;
            }

            return Reject("An unexpected line appears in the research block; only CLAIM and SOURCE "
                          "lines are permitted between the sentinels.");
        }

        if (!haveClaim) return Reject("The research block contains no CLAIM line.");

        std::string gateDiagnostic;
        if (!EnglishGate(claim, gateDiagnostic)) return Reject(gateDiagnostic);
        for (auto const& source : parsedSources)
            if (!EnglishGate(source.title, gateDiagnostic)) return Reject(gateDiagnostic);

        // Identical (pathOrUrl, sha256) sources are one recorded source.
        std::vector<ResearchSourceCitation> uniqueSources;
        std::set<std::pair<std::string, std::string>> seen;
        for (auto& source : parsedSources)
            if (seen.emplace(source.pathOrUrl, source.sha256).second)
                uniqueSources.push_back(std::move(source));

        ResearchParseResult result;
        result.ok = true;
        result.finding.producingCli = std::string(cliKey);
        result.finding.claimEn = std::move(claim);
        result.finding.sources = std::move(uniqueSources);
        result.finding.verificationState = "UNVERIFIED";
        for (auto const& source : result.finding.sources)
            if (!source.accessedAtUtc.empty() &&
                source.accessedAtUtc > result.finding.freshnessUtc)
                result.finding.freshnessUtc = source.accessedAtUtc;
        return result;
    }

    std::string BuildResearchPrompt(ResearchRequest const& request, std::string const& cliKey)
    {
        std::string prompt;
        prompt += "You are the " + cliKey + " research participant for Mayasaba.\n";
        prompt += "Project: " + request.projectId + "\n";
        prompt += "Question identity: " + request.questionId + "\n";
        prompt += "Research session: " + request.sessionId + "\n";
        prompt += "Authorized scope digest: " + request.authorizedScopeDigest + "\n";
        prompt += "Context digest: " + request.contextDigest + "\n";
        prompt += "Approved epoch: " + std::to_string(request.approvedEpoch) + "\n\n";
        prompt += "Question (frozen; do not alter or restate it):\n";
        prompt += request.questionEn + "\n\n";
        prompt += "Research this question with your own native tools. Do not invent sources; cite only "
                  "sources you actually observed.\n\n";
        prompt += "Reply with exactly one block in this grammar:\n";
        prompt += "MAYASABA_RESEARCH_V1\n";
        prompt += "CLAIM: <one line of English prose>\n";
        prompt += "SOURCE: <origin> | <title> | <path-or-url> | <sha256-or-dash> | <accessed-utc-or-dash>\n";
        prompt += "(zero to eight SOURCE lines)\n";
        prompt += "END_MAYASABA_RESEARCH_V1\n\n";
        prompt += "If you cannot research this question, reply with exactly one line instead:\n";
        prompt += "MAYASABA_RESEARCH_UNAVAILABLE: <one line of English reason>\n";
        return prompt;
    }

    ResearchOutcome ConductResearch(mayasaba::Storage& storage,
                                    ResearchDispatcher const& dispatch,
                                    ResearchRequest const& request)
    {
        ResearchOutcome outcome;
        outcome.sessionId = request.sessionId;

        auto refuse = [&outcome](std::string reason)
        {
            outcome.ok = false;
            outcome.errorEn = std::move(reason);
            return outcome;
        };

        if (request.sessionId.empty()) return refuse("The research request has no session identity.");
        if (request.projectId.empty()) return refuse("The research request has no project identity.");
        if (request.questionId.empty()) return refuse("The research request has no question identity.");
        if (request.questionEn.empty()) return refuse("The research request has no English question.");
        // The frozen question is a deliverable the CLIs will work from and the
        // session will store, so it passes the same English-only gate as a
        // finding's CLAIM and titles. No second word list is introduced.
        {
            std::string questionGateDiagnostic;
            if (!EnglishGate(request.questionEn, questionGateDiagnostic))
                return refuse(questionGateDiagnostic.empty()
                                  ? "The research question is not English-only prose."
                                  : questionGateDiagnostic);
        }
        if (request.authorizedScopeDigest.empty())
            return refuse("The research request has no authorized scope digest.");
        if (!request.researchAuthorized)
            return refuse("Research is not authorized for this request.");
        if (!dispatch) return refuse("No research dispatcher is available.");

        ResearchSessionStorageRecord session;
        session.sessionId = request.sessionId;
        session.projectId = request.projectId;
        session.questionId = request.questionId;
        session.questionEn = request.questionEn;
        session.authorizedScopeDigest = request.authorizedScopeDigest;
        session.approvedEpoch = request.approvedEpoch;
        session.contextDigest = request.contextDigest;
        session.participatingClis.assign(kResearchCliKeys.begin(), kResearchCliKeys.end());
        session.state = "PLANNED";
        session.createdAtUtc = UtcTimestampNow();
        session.updatedAtUtc = session.createdAtUtc;
        storage.SaveResearchSession(session);

        session.state = "RUNNING";
        session.updatedAtUtc = UtcTimestampNow();
        storage.SaveResearchSession(session);

        std::size_t findingsRecorded = 0;
        for (char const* key : kResearchCliKeys)
        {
            std::string const cliKey(key);
            std::string const prompt = BuildResearchPrompt(request, cliKey);

            ResearchDispatch dispatched;
            bool dispatchThrew = false;
            std::string dispatchError;
            try
            {
                dispatched = dispatch(cliKey, prompt);
            }
            catch (std::exception const& ex)
            {
                dispatchThrew = true;
                dispatchError = ex.what();
            }
            catch (...)
            {
                dispatchThrew = true;
                dispatchError = "The CLI dispatch threw an unknown exception.";
            }

            if (dispatchThrew)
            {
                outcome.failedClis.push_back(cliKey);
                outcome.failureReasonsEn.push_back(cliKey + ": " + dispatchError);
                continue;
            }
            if (!dispatched.ok)
            {
                outcome.failedClis.push_back(cliKey);
                outcome.failureReasonsEn.push_back(
                    cliKey + ": " + (dispatched.errorEn.empty()
                                        ? "The CLI dispatch did not succeed."
                                        : dispatched.errorEn));
                continue;
            }
            if (dispatched.output.empty())
            {
                outcome.failedClis.push_back(cliKey);
                outcome.failureReasonsEn.push_back(cliKey + ": The CLI returned no output.");
                continue;
            }

            ResearchParseResult const parsed = ParseResearchOutput(cliKey, dispatched.output);
            if (parsed.unavailable)
            {
                if (!parsed.diagnosticEn.empty())
                {
                    outcome.failedClis.push_back(cliKey);
                    outcome.failureReasonsEn.push_back(cliKey + ": " + parsed.diagnosticEn);
                    continue;
                }
                outcome.unavailableClis.push_back(cliKey);
                outcome.failureReasonsEn.push_back(
                    cliKey + ": unavailable: " + parsed.unavailableReasonEn);
                continue;
            }
            if (!parsed.ok)
            {
                outcome.failedClis.push_back(cliKey);
                outcome.failureReasonsEn.push_back(
                    cliKey + ": " +
                    (parsed.diagnosticEn.empty() ? "The CLI output could not be parsed."
                                                 : parsed.diagnosticEn));
                continue;
            }

            ResearchFindingStorageRecord finding = parsed.finding;
            finding.sessionId = request.sessionId;
            finding.projectId = request.projectId;
            finding.findingId = cliKey + ":" + request.sessionId;
            finding.createdAtUtc = UtcTimestampNow();
            finding.updatedAtUtc = finding.createdAtUtc;
            try
            {
                storage.SaveResearchFinding(finding);
                ++findingsRecorded;
            }
            catch (std::exception const& ex)
            {
                outcome.failedClis.push_back(cliKey);
                outcome.failureReasonsEn.push_back(cliKey + ": " + ex.what());
            }
            catch (...)
            {
                outcome.failedClis.push_back(cliKey);
                outcome.failureReasonsEn.push_back(cliKey + ": The finding could not be recorded.");
            }
        }

        session.state = findingsRecorded == kResearchCliKeys.size()
                            ? "COMPLETE"
                            : (findingsRecorded > 0 ? "PARTIAL" : "BLOCKED");
        session.updatedAtUtc = UtcTimestampNow();
        storage.SaveResearchSession(session);

        outcome.state = session.state;
        outcome.findingsRecorded = findingsRecorded;
        outcome.ok = session.state == "COMPLETE" || session.state == "PARTIAL";
        return outcome;
    }
}
