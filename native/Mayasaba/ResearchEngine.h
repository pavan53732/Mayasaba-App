#pragma once
// UXE-08 Research Engine (first slice).
//
// A controller service that conducts ONE authorized research assignment by
// sending the same frozen question separately to Hermes Agent CLI, Kilo Code
// CLI and Claude Code CLI through an injected dispatcher, parsing each CLI's
// bounded structured findings, and persisting the session and findings through
// Storage.
//
// This engine opens no network path of its own. The dispatcher is where a CLI's
// own native web tools would run; in tests it is a fake. Nothing here simulates
// research, invents sources, or claims a fetch was verified.
//
// DURABLE PROMPT PATH. Every research prompt is persisted and receipted through
// MCF-v2 (McfDispatcher, Message Delivery machine #3) before the CLI transport
// is invoked: one outbox envelope plus its command receipt, an attempt record,
// then the invocation; a usable reply is admitted to the inbox before the
// outbox is acknowledged. A caller therefore cannot turn this engine into a
// direct adapter call with no durable record, and a repeated logical operation
// is a duplicate rather than a second CLI launch.
//
// VERIFICATION. A citation is VERIFIED only from a controller-observed fetched
// page whose URL and content digest match the citation, and only when the
// observation is attributed to the same CLI that produced the finding. A CLI's
// own prose that it searched or fetched is attribution, never verification, so
// a reported URL or sha256 stays unverified. Hermes stream-json exposes its
// native tool records, so its search and fetch events are observable; Kilo Code
// and Claude Code expose none in the invoked formats.
// ObserveNativeWebToolProtocol reports that per CLI instead of implying
// coverage.
//
// OWNERSHIP. Storage owns the durable research records (Storage.h
// ResearchSessionStorageRecord / ResearchFindingStorageRecord). This engine only
// fills them from parsed CLI output and asks Storage to persist them; it holds
// no authority of its own and is not an authoritative state machine. The
// `state` field is a status on a research record (PLANNED | RUNNING | PARTIAL |
// COMPLETE | BLOCKED), not a thirteenth machine (AGENTS.md §4.3).

#include "Storage.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace mayasaba::research
{
    // The three CLIs, in the canonical order the product uses. This order and
    // these keys MUST match gateway::CliKey (AgentGateway.h): "hermes",
    // "kilo-code", "claude-code". There is no fourth CLI.
    inline constexpr std::array<char const*, 3> kResearchCliKeys{ "hermes", "kilo-code", "claude-code" };

    // Bounds of the pinned output grammar. Nothing larger is parsed.
    constexpr std::size_t kMaxResearchOutputBytes = 16384;
    constexpr std::size_t kMaxResearchSources = 8;
    constexpr std::size_t kMaxResearchClaimBytes = 2000;
    constexpr std::size_t kMaxResearchSourceTitleBytes = 300;
    constexpr std::size_t kMaxResearchSourcePathBytes = 2048;

    // One native web-tool event, as the adapter observed it.
    //
    // A search result snippet and a fetched page are DIFFERENT observations and
    // are never merged: a snippet is a search engine's excerpt, while a fetched
    // page is content a native web-fetch/extract tool actually retrieved.
    //
    // The events come from the adapter's own native tool records
    // (CliAdapters.h InvocationOutcome::webToolEvents) or from a controller
    // supplying an already recorded observation; an event never comes from text
    // a CLI wrote about itself. `cliKey` is the producing CLI, and a finding is
    // verified only by events of its own producing CLI.
    enum class ResearchToolEventKind
    {
        SearchSnippet = 0,
        FetchedPage
    };

    struct ResearchToolEvent
    {
        ResearchToolEventKind kind{ ResearchToolEventKind::SearchSnippet };
        std::string cliKey;            // which CLI's native tool produced it
        std::string query;             // search query, when the tool reported one
        std::string url;               // exact URL identity the tool reported
        std::string contentSha256;     // lowercase hex of fetched bytes; empty for a snippet
        std::string nativeToolResultId;
        std::string observedAtUtc;
    };

    // What each CLI's invoked output protocol can report about native web
    // tools. The per-CLI entries are the observation; the two aggregate flags
    // are the all-three capability and are true only when every CLI exposes it,
    // because research requires all three and a partial exposure must never be
    // rounded up to a capability. reasonEn names each CLI's case precisely.
    struct ResearchNativeWebToolObservation
    {
        struct CliProtocol
        {
            std::string cliKey;
            bool searchEventsExposed{ false };
            bool fetchEventsExposed{ false };
            std::string reasonEn;
        };
        std::array<CliProtocol, 3> clis{};
        bool searchEventsExposed{ false };
        bool fetchEventsExposed{ false };
        std::string reasonEn;
    };

    ResearchNativeWebToolObservation ObserveNativeWebToolProtocol();

    // How a recorded SOURCE origin describes the retrieval. Registered origins
    // are "web-search-snippet" and "web-fetched-page" (case-insensitive);
    // anything else -- including the older generic "web" -- is Unspecified and
    // is never treated as a fetched page. This is the CLI's own description,
    // not controller evidence.
    enum class ResearchSourceRetrieval
    {
        Unspecified = 0,
        SearchSnippet,
        FetchedPage
    };

    ResearchSourceRetrieval ClassifyResearchSourceOrigin(std::string_view origin);

    // One authorized research assignment. The caller supplies the already
    // authorized identity; this engine neither derives nor grants it.
    struct ResearchRequest
    {
        std::string sessionId;
        std::string projectId;
        std::string questionId;
        std::string questionEn;
        std::string authorizedScopeDigest;
        std::string contextDigest;
        std::uint64_t approvedEpoch{ 0 };
        bool researchAuthorized{ false };
        // Native web-tool events the controller already observed for this
        // assignment, in addition to those each dispatch reports. Empty when
        // none were observed, and an empty list verifies nothing. Each event's
        // cliKey must name the CLI that produced it: an event from one CLI never
        // verifies another CLI's citation. A CLI's own claim about searching or
        // fetching is never one of these.
        std::vector<ResearchToolEvent> observedToolEvents;
    };

    // Result of asking one CLI to research. `unavailable` means the CLI answered
    // that it cannot research; `ok` means it produced output worth parsing.
    struct ResearchDispatch
    {
        bool ok{ false };
        bool unavailable{ false };
        bool cancelled{ false };
        bool timedOut{ false };
        std::string output;
        std::string errorEn;
        std::string observedSessionRef;
        // Native web-tool events the adapter observed in this CLI's own output,
        // already attributed to it. Empty when the invoked protocol exposes
        // none; nativeWebToolReasonEn distinguishes "exposed none this turn"
        // from "cannot expose any".
        std::vector<ResearchToolEvent> observedToolEvents;
        std::string nativeWebToolReasonEn;
    };

    using ResearchDispatcher = std::function<ResearchDispatch(std::string const& cliKey,
                                                              std::string const& prompt)>;

    // What the durable MCF path did for one CLI's prompt. A caller can inspect
    // the recorded receipt instead of trusting that a dispatch occurred.
    struct ResearchCliDispatchRecord
    {
        std::string cliKey;
        std::string operationId;
        std::string envelopeId;
        std::string responseEnvelopeId;
        bool delivered{ false };
        bool duplicate{ false };
        bool deadLettered{ false };
        // Native web-tool events this CLI's dispatch reported. Zero is normal:
        // it means no web tool ran, or the invoked format cannot expose one
        // (see ResearchOutcome::nativeWebTools).
        std::size_t observedToolEvents{ 0 };
        std::string dispositionEn;
    };

    struct ResearchOutcome
    {
        bool ok{ false };
        std::string sessionId;
        std::string state;
        std::size_t findingsRecorded{ 0 };
        // Citations that a controller-observed fetched page verified, counted
        // across findings. It stays 0 when the invoked protocol exposed no
        // fetch event or when no citation's URL and digest agreed with one.
        std::size_t verifiedSources{ 0 };
        std::vector<ResearchCliDispatchRecord> dispatches;
        ResearchNativeWebToolObservation nativeWebTools;
        std::vector<std::string> unavailableClis;
        std::vector<std::string> failedClis;
        std::vector<std::string> failureReasonsEn;
        std::string errorEn;
    };

    struct ResearchParseResult
    {
        bool ok{ false };
        bool unavailable{ false };
        // True when the product's English-only gate rejected the reply. The
        // rejected prose is never carried on the result or stored durably.
        bool languageRejected{ false };
        std::string unavailableReasonEn;
        mayasaba::ResearchFindingStorageRecord finding;
        std::string diagnosticEn;
    };

    // ------------------------------------------------------------------
    // PINNED OUTPUT GRAMMAR (the contract).
    //
    // A successful answer is exactly one block:
    //
    //   MAYASABA_RESEARCH_V1
    //   CLAIM: <one line of English prose>
    //   SOURCE: <origin> | <title> | <path-or-url> | <sha256-or-dash> | <accessed-utc-or-dash>
    //   (zero to eight SOURCE lines)
    //   END_MAYASABA_RESEARCH_V1
    //
    // A CLI that cannot research answers instead with exactly one line:
    //
    //   MAYASABA_RESEARCH_UNAVAILABLE: <one line of English reason>
    //
    // Parsing is all-or-nothing: no partial acceptance. The output is trimmed,
    // rejected above 16384 bytes, and must have exactly one opening and one
    // closing sentinel as its first and last non-empty lines. Exactly one
    // non-empty CLAIM (at most 2000 bytes) and 0..8 SOURCE lines with exactly
    // five ' | ' fields are accepted; every other line, a duplicate CLAIM, a
    // sentinel in the wrong place or too many sources rejects the whole output.
    // origin, title (<= 300 bytes) and pathOrUrl (<= 2048 bytes) are non-empty;
    // sha256 is '-' or exactly 64 lowercase hex characters; accessedAtUtc is '-'
    // or kept verbatim. For web sources the prompt asks for the registered
    // origin "web-search-snippet" (a result the CLI did not open) or
    // "web-fetched-page" (a page it says it fetched), so snippet and page
    // content stay distinguishable in the durable origin field; any other
    // origin string is accepted and classified Unspecified. The product's
    // English-only gate
    // (mayasaba::validation::ValidationRepairEngine::CheckEnglishProseOnly)
    // runs on the CLAIM and on each title, and on the unavailable reason.
    //
    // The finding this parser returns has producingCli, claimEn, sources,
    // freshnessUtc and verificationState set. Its session/project identity and
    // findingId need the request's session id, so ConductResearch completes
    // them (findingId = cliKey + ":" + sessionId). verificationState is always
    // UNVERIFIED here and every citation.verified is false: this parser sees no
    // fetch observation, and ConductResearch may verify a citation only from a
    // controller-observed fetched page. freshnessUtc is the lexicographically
    // latest non-empty accessedAtUtc among the recorded (deduplicated) sources,
    // else empty; accessedAtUtc values are compared as recorded UTC text, not
    // parsed. Identical (pathOrUrl, sha256) sources are recorded once.
    // ------------------------------------------------------------------
    ResearchParseResult ParseResearchOutput(std::string_view cliKey, std::string const& output);

    // The stable logical identity of one CLI's research prompt dispatch.
    // Together with the project it forms the MCF idempotency identity, so a
    // repeat presents the same operation instead of a second CLI launch.
    std::string ResearchPromptOperationKey(std::string const& sessionId, std::string const& cliKey);

    // Conducts one assignment. Refuses before writing anything when a required
    // request identity is empty, the project identity is neither a canonical
    // UUID nor resolvable through its project record to the canonical domain
    // UUID (a legacy key is never hashed into an MCF identity), a session with
    // this identity is already recorded (a repeat would duplicate its authority),
    // the question fails the product's English-only gate
    // (mayasaba::validation::ValidationRepairEngine::CheckEnglishProseOnly,
    // the same gate a finding's CLAIM and titles pass), research is not
    // authorized, or no dispatcher is available (ok=false, errorEn says which).
    //
    // Otherwise it saves the session as PLANNED then RUNNING and, for each CLI,
    // persists the prompt as one MCF outbox envelope with its command receipt,
    // records the attempt, invokes the CLI transport exactly once, admits a
    // usable reply to the inbox before acknowledging the outbox, and saves the
    // parsed finding. One attempt is the policy: an agent invocation is not
    // automatically repeatable (it consumes provider usage and may have
    // external effects), so a failure is dead-lettered for explicit recovery
    // instead of being retried behind the user's back. It saves the final
    // session state: COMPLETE (three findings), PARTIAL (at least one) or
    // BLOCKED (none).
    // ok is true only for COMPLETE or PARTIAL; a BLOCKED run is still recorded
    // truthfully with its per-CLI reasons in failureReasonsEn. A silent or
    // unusable CLI produces no finding and is never filled in.
    ResearchOutcome ConductResearch(mayasaba::Storage& storage,
                                    ResearchDispatcher const& dispatch,
                                    ResearchRequest const& request);

    // The prompt for one CLI. It contains the frozen question, the pinned
    // grammar and the CLI's own name, and is built from the request alone: it
    // can contain no other CLI's output. Prompts for the three CLIs differ only
    // by the CLI name.
    std::string BuildResearchPrompt(ResearchRequest const& request, std::string const& cliKey);
}
