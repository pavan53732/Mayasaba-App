#include "ResearchEngine.h"

#include "CanonicalJson.h"
#include "CliAdapters.h"
#include "McfDispatcher.h"
#include "ValidationRepairEngine.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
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
        constexpr std::string_view kUnavailablePrefix = "MAYASABA_RESEARCH_UNAVAILABLE: ";
        constexpr std::string_view kFieldSeparator = " | ";
        // These mirror Storage's ValidateResearchFinding bounds. The parser is
        // the admission contract for a CLI answer, so a field the store would
        // refuse is refused here with a grammar diagnostic instead of turning a
        // grammatical answer into a storage failure.
        constexpr std::size_t kMaxSourceOriginBytes = 200;
        constexpr std::size_t kMaxAccessedAtBytes = 40;
        // Storage bounds every research identity to 256 bytes; a finding id is
        // the CLI key, a colon and the session id.
        constexpr std::size_t kMaxFindingIdBytes = 256;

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

        // A language refusal reports a fixed English reason. The gate's own
        // diagnostic can quote the offending token, and that prose must not be
        // repeated into a durable record or a user-facing message.
        ResearchParseResult RejectLanguage()
        {
            ResearchParseResult result;
            result.languageRejected = true;
            result.diagnosticEn =
                "The CLI reply is not English-only prose, so it was not recorded.";
            return result;
        }

        // A JSON string literal for the MCF prompt payload. The payload is the
        // durable record of what was sent, so the prompt is carried verbatim
        // (only JSON-escaped), never summarized or truncated.
        void AppendJsonString(std::string& out, std::string_view value)
        {
            out.push_back('"');
            for (unsigned char const c : value)
            {
                switch (c)
                {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20)
                    {
                        char buffer[8]{};
                        std::snprintf(buffer, sizeof buffer, "\\u%04x", static_cast<unsigned>(c));
                        out += buffer;
                    }
                    else
                    {
                        out.push_back(static_cast<char>(c));
                    }
                    break;
                }
            }
            out.push_back('"');
        }

        std::string AsciiLower(std::string_view value)
        {
            std::string lowered;
            lowered.reserve(value.size());
            for (char c : value)
                lowered.push_back(static_cast<char>(
                    std::tolower(static_cast<unsigned char>(c))));
            return lowered;
        }

        // Applies controller-observed fetched-page events to a parsed finding.
        // A citation is verified only when an observed FetchedPage names the
        // same URL and its observed content digest agrees with the citation's
        // recorded digest (when the citation recorded one). A snippet origin is
        // never upgraded: a search excerpt is not the page. Returns how many
        // citations were verified.
        std::size_t ApplyObservedToolEvents(ResearchFindingStorageRecord& finding,
                                           std::vector<ResearchToolEvent> const& events)
        {
            std::size_t verified = 0;
            for (auto& source : finding.sources)
            {
                if (ClassifyResearchSourceOrigin(source.origin) ==
                    ResearchSourceRetrieval::SearchSnippet)
                    continue;
                for (auto const& event : events)
                {
                    if (event.kind != ResearchToolEventKind::FetchedPage) continue;
                    // An observation belongs to the CLI that made it. Another
                    // CLI fetching the same URL is not evidence for this
                    // finding, and cross-agent agreement is never verification.
                    if (event.cliKey != finding.producingCli) continue;
                    if (event.url.empty() || event.url != source.pathOrUrl) continue;
                    // Fetched content without a digest identity is not evidence
                    // of which bytes were retrieved.
                    if (!IsLowercaseSha256(event.contentSha256)) continue;
                    // Agreement requires both digests. A citation that recorded
                    // none cannot be checked against the observed bytes, so it
                    // fails closed rather than verifying on the URL alone.
                    if (!IsLowercaseSha256(source.sha256) ||
                        source.sha256 != event.contentSha256) continue;
                    source.verified = true;
                    ++verified;
                    break;
                }
            }
            return verified;
        }
    }

    ResearchNativeWebToolObservation ObserveNativeWebToolProtocol()
    {
        ResearchNativeWebToolObservation observation;
        // The adapter is the only place a native tool event can be observed, so
        // its per-CLI statement is the source of this one. Nothing is restated
        // here that could drift from what ParseCliOutput actually reads.
        bool allExposeSearch = true;
        bool allExposeFetch = true;
        for (std::size_t i = 0; i < kResearchCliKeys.size(); ++i)
        {
            auto const cli = static_cast<gateway::Cli>(i);
            adapters::NativeWebToolObservation const adapter =
                adapters::ObserveNativeWebToolProtocol(cli);
            auto& entry = observation.clis[i];
            entry.cliKey = kResearchCliKeys[i];
            entry.searchEventsExposed = adapter.searchEventsExposed;
            entry.fetchEventsExposed = adapter.fetchEventsExposed;
            entry.reasonEn = adapter.reasonEn;
            allExposeSearch = allExposeSearch && adapter.searchEventsExposed;
            allExposeFetch = allExposeFetch && adapter.fetchEventsExposed;
        }
        // All three are required for a three-agent research result, so a partial
        // exposure is reported per CLI and never rounded up here.
        observation.searchEventsExposed = allExposeSearch;
        observation.fetchEventsExposed = allExposeFetch;
        observation.reasonEn = "Native web-tool event exposure is reported per CLI. ";
        for (auto const& entry : observation.clis)
            observation.reasonEn += entry.cliKey + ": " + entry.reasonEn + " ";
        observation.reasonEn +=
            "The aggregate flags are true only when all three CLIs expose the event, because "
            "research requires all three. A citation is verified only by a controller-observed "
            "fetch of the CLI that produced its finding.";
        return observation;
    }

    ResearchSourceRetrieval ClassifyResearchSourceOrigin(std::string_view origin)
    {
        std::string const lowered = AsciiLower(origin);
        if (lowered == "web-search-snippet") return ResearchSourceRetrieval::SearchSnippet;
        if (lowered == "web-fetched-page") return ResearchSourceRetrieval::FetchedPage;
        return ResearchSourceRetrieval::Unspecified;
    }

    std::string ResearchPromptOperationKey(std::string const& sessionId, std::string const& cliKey)
    {
        return "research:" + sessionId + ":" + cliKey;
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
                // The rejected prose is never carried on the result: only the
                // fixed English reason is returned.
                ResearchParseResult result = RejectLanguage();
                result.unavailable = true;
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
                if (citation.origin.size() > kMaxSourceOriginBytes)
                    return Reject("A SOURCE origin exceeds " +
                                  std::to_string(kMaxSourceOriginBytes) + " bytes.");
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
                if (fields[4] == "-")
                {
                    // Not supplied.
                }
                else
                {
                    if (fields[4].empty())
                        return Reject("A SOURCE accessed-at field is empty; use '-' when no time was recorded.");
                    if (fields[4].size() > kMaxAccessedAtBytes)
                        return Reject("A SOURCE accessed-at value exceeds " +
                                      std::to_string(kMaxAccessedAtBytes) + " bytes.");
                    citation.accessedAtUtc = fields[4];
                }
                // This parser sees no fetch observation, so no citation is
                // verified here. A reported hash is attribution only;
                // ConductResearch may set verified from a controller-observed
                // fetched page of the same CLI.
                citation.verified = false;
                parsedSources.push_back(std::move(citation));
                continue;
            }

            return Reject("An unexpected line appears in the research block; only CLAIM and SOURCE "
                          "lines are permitted between the sentinels.");
        }

        if (!haveClaim) return Reject("The research block contains no CLAIM line.");

        std::string gateDiagnostic;
        if (!EnglishGate(claim, gateDiagnostic)) return RejectLanguage();
        for (auto const& source : parsedSources)
            if (!EnglishGate(source.title, gateDiagnostic)) return RejectLanguage();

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
        prompt += "For <origin> use \"repository\" or \"document\" for local sources, and for web "
                  "sources use \"web-search-snippet\" for a search result you did not open or "
                  "\"web-fetched-page\" for a page your own web-fetch tool actually retrieved. "
                  "Do not call a snippet a fetched page.\n";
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
        outcome.nativeWebTools = ObserveNativeWebToolProtocol();

        auto refuse = [&outcome](std::string reason)
        {
            outcome.ok = false;
            outcome.errorEn = std::move(reason);
            return outcome;
        };

        if (request.sessionId.empty()) return refuse("The research request has no session identity.");
        if (request.projectId.empty()) return refuse("The research request has no project identity.");
        // MCF identity is the project's canonical domain UUID. A legacy storage
        // key is never hashed into one: it is resolved through the project
        // record to the domain id, and refused when no such identity exists.
        std::string mcfProjectId = request.projectId;
        if (!canonical::IsCanonicalUuid(mcfProjectId))
        {
            auto const project = storage.Project(request.projectId);
            if (!project)
                return refuse("The research project identity is not a canonical UUID and no project "
                              "record resolves it to one, so no durable MCF record can identify the prompt.");
            if (!canonical::IsCanonicalUuid(project->domainId))
                return refuse("The project's recorded domain identity is not a canonical UUID, so no "
                              "durable MCF record can identify the prompt.");
            mcfProjectId = project->domainId;
        }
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
        // Refuse before any write rather than save a session whose findings can
        // never be stored: Storage bounds every identity to 256 bytes.
        for (char const* key : kResearchCliKeys)
        {
            if (request.sessionId.size() + std::string_view(key).size() + 1 > kMaxFindingIdBytes)
                return refuse("The research session identity is too long to form a bounded finding identity.");
        }
        // The MCF dispatcher bounds an ordering scope to 200 bytes because the
        // reply scope appends a suffix. "research:" + session + ":" + cli is the
        // longest scope written here.
        if (request.sessionId.size() + 21 > 200)
            return refuse("The research session identity is too long to form a bounded MCF ordering scope.");

        // One session identity conducts one assignment. A repeat would re-save
        // the same session and could downgrade a COMPLETE record because every
        // prompt is now a duplicate, so it is refused before anything changes.
        if (storage.GetResearchSession(request.projectId, request.sessionId).has_value())
            return refuse("This research session is already recorded; a repeated run would duplicate "
                          "its authority. Start a new session.");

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

        mcf::DispatcherPolicy policy;
        // An agent invocation is not automatically repeatable: it consumes the
        // user's provider usage and may have external effects. One attempt,
        // then the envelope is dead-lettered for an explicit recovery decision.
        policy.maxAttempts = 1;
        mcf::McfDispatcher durable(storage, policy);

        std::size_t findingsRecorded = 0;
        for (char const* key : kResearchCliKeys)
        {
            std::string const cliKey(key);
            std::string const prompt = BuildResearchPrompt(request, cliKey);

            mcf::DispatchRequest message;
            message.projectId = mcfProjectId;
            message.approvedEpoch = std::to_string(request.approvedEpoch);
            message.sessionId = request.sessionId;
            // Research is not a Chat turn, so there is no Chat contribution.
            // The authorized question is the identity this prompt belongs to,
            // and it is what the inbound reply is matched against.
            message.contributionId = request.questionId;
            message.contextDigest = request.contextDigest;
            message.operationKey = ResearchPromptOperationKey(request.sessionId, cliKey);
            message.orderingScope = "research:" + request.sessionId + ":" + cliKey;
            message.recipient = cliKey;
            message.payloadType = "ResearchPrompt";
            message.payload = "{\"cli\":";
            AppendJsonString(message.payload, cliKey);
            message.payload += ",\"prompt\":";
            AppendJsonString(message.payload, prompt);
            message.payload += ",\"question_id\":";
            AppendJsonString(message.payload, request.questionId);
            message.payload += ",\"session_id\":";
            AppendJsonString(message.payload, request.sessionId);
            message.payload += "}";

            ResearchDispatch dispatched;
            ResearchParseResult parsedReply;
            bool transportInvoked = false;
            auto deliver = [&](McfOutboxRecord const& record) -> mcf::DeliveryAttempt
            {
                transportInvoked = true;
                mcf::DeliveryAttempt attempt;
                // What is invoked must be exactly what was persisted. The
                // outbox payload is canonical, so the prompt's canonical form
                // is compared byte-for-byte before the transport runs; a
                // mismatch is dead-lettered rather than sent unrecorded.
                auto const persisted = canonical::Canonicalize(message.payload);
                if (!persisted.ok() || record.envelope.payload != persisted.bytes)
                {
                    attempt.errorMessage =
                        "The durable prompt record does not match the prompt to send; nothing was invoked.";
                    return attempt;
                }
                try
                {
                    dispatched = dispatch(cliKey, prompt);
                }
                catch (std::exception const& ex)
                {
                    attempt.errorMessage = std::string("The CLI dispatch threw: ") + ex.what();
                    return attempt;
                }
                catch (...)
                {
                    attempt.errorMessage = "The CLI dispatch threw an unknown exception.";
                    return attempt;
                }

                attempt.cancelled = dispatched.cancelled;
                attempt.timedOut = dispatched.timedOut;
                attempt.observedSessionRef = dispatched.observedSessionRef;
                if (!dispatched.ok)
                {
                    attempt.errorMessage = dispatched.errorEn.empty()
                        ? std::string("The CLI dispatch did not succeed.")
                        : dispatched.errorEn;
                    return attempt;
                }
                if (dispatched.output.empty())
                {
                    attempt.errorMessage = "The CLI returned no output.";
                    return attempt;
                }
                // A reply is admitted to the inbox only when it is usable: an
                // unavailable answer, or a block that passes the grammar. A
                // rejected reply (including non-English prose) is never stored
                // as admitted transport content.
                parsedReply = ParseResearchOutput(cliKey, dispatched.output);
                if (parsedReply.unavailable && parsedReply.diagnosticEn.empty())
                {
                    attempt.ok = true;
                    attempt.responseText = dispatched.output;
                    return attempt;
                }
                if (!parsedReply.ok)
                {
                    attempt.errorMessage = parsedReply.diagnosticEn.empty()
                        ? std::string("The CLI output could not be parsed.")
                        : parsedReply.diagnosticEn;
                    return attempt;
                }
                attempt.ok = true;
                attempt.responseText = dispatched.output;
                return attempt;
            };

            mcf::DispatchOutcome const delivery = durable.Deliver(message, deliver);

            ResearchCliDispatchRecord recorded;
            recorded.cliKey = cliKey;
            recorded.operationId = delivery.operationId;
            recorded.envelopeId = delivery.envelopeId;
            recorded.responseEnvelopeId = delivery.responseEnvelopeId;
            recorded.delivered = delivery.delivered;
            recorded.duplicate = delivery.duplicate;
            recorded.deadLettered = delivery.deadLettered;
            recorded.observedToolEvents = dispatched.observedToolEvents.size();
            recorded.dispositionEn = delivery.delivered
                ? "delivered"
                : (delivery.duplicate
                    ? "duplicate"
                    : (delivery.deadLettered ? "dead-lettered" : "not delivered"));
            outcome.dispatches.push_back(recorded);

            if (!transportInvoked)
            {
                // MCF refused or deduplicated before any CLI was invoked. That
                // is a dispatch failure, never CLI unavailability.
                outcome.failedClis.push_back(cliKey);
                outcome.failureReasonsEn.push_back(
                    cliKey + ": " + (delivery.errorEn.empty()
                        ? std::string("The prompt was not delivered from its durable MCF record.")
                        : delivery.errorEn));
                continue;
            }
            if (!delivery.delivered)
            {
                // An installation problem is not the same finding as a CLI that
                // ran and failed. The dispatcher's `unavailable` verdict decides
                // which list the reason belongs to.
                if (dispatched.unavailable)
                {
                    outcome.unavailableClis.push_back(cliKey);
                    outcome.failureReasonsEn.push_back(
                        cliKey + ": unavailable: " +
                        (dispatched.errorEn.empty() ? delivery.errorEn : dispatched.errorEn));
                }
                else
                {
                    outcome.failedClis.push_back(cliKey);
                    outcome.failureReasonsEn.push_back(
                        cliKey + ": " +
                        (delivery.errorEn.empty()
                            ? (dispatched.errorEn.empty()
                                ? std::string("The CLI dispatch did not succeed.")
                                : dispatched.errorEn)
                            : delivery.errorEn));
                }
                continue;
            }

            // The admitted reply is the one the inbox holds; it must be the
            // exact text the CLI produced, or it is not used.
            if (delivery.responseText != dispatched.output)
            {
                outcome.failedClis.push_back(cliKey);
                outcome.failureReasonsEn.push_back(
                    cliKey + ": The admitted reply differs from the observed CLI output, so it was not used.");
                continue;
            }
            if (parsedReply.unavailable)
            {
                outcome.unavailableClis.push_back(cliKey);
                outcome.failureReasonsEn.push_back(
                    cliKey + ": unavailable: " + parsedReply.unavailableReasonEn);
                continue;
            }
            if (!parsedReply.ok)
            {
                outcome.failedClis.push_back(cliKey);
                outcome.failureReasonsEn.push_back(
                    cliKey + ": " + (parsedReply.diagnosticEn.empty()
                        ? std::string("The CLI output could not be parsed.")
                        : parsedReply.diagnosticEn));
                continue;
            }

            ResearchFindingStorageRecord finding = parsedReply.finding;
            finding.sessionId = request.sessionId;
            finding.projectId = request.projectId;
            finding.findingId = cliKey + ":" + request.sessionId;
            finding.createdAtUtc = UtcTimestampNow();
            finding.updatedAtUtc = finding.createdAtUtc;
            // Only a controller-observed fetched page can verify a citation; a
            // CLI's own prose about searching or fetching cannot. The events
            // considered are this CLI's: its own dispatch record plus any
            // controller-supplied observation attributed to the same CLI.
            std::vector<ResearchToolEvent> observedEvents;
            for (auto const& event : request.observedToolEvents)
                if (event.cliKey == cliKey) observedEvents.push_back(event);
            for (auto const& event : dispatched.observedToolEvents)
                observedEvents.push_back(event);
            std::size_t const verified =
                ApplyObservedToolEvents(finding, observedEvents);
            outcome.verifiedSources += verified;
            finding.verificationState =
                (!finding.sources.empty() && verified == finding.sources.size())
                    ? "VERIFIED"
                    : "UNVERIFIED";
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
