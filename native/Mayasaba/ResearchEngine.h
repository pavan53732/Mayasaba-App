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
// research, invents sources, or claims a fetch was verified. Every citation is
// recorded unverified because this slice observed no fetch, and a reported
// sha256 is attribution only.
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
    };

    // Result of asking one CLI to research. `unavailable` means the CLI answered
    // that it cannot research; `ok` means it produced output worth parsing.
    struct ResearchDispatch
    {
        bool ok{ false };
        bool unavailable{ false };
        std::string output;
        std::string errorEn;
        std::string observedSessionRef;
    };

    using ResearchDispatcher = std::function<ResearchDispatch(std::string const& cliKey,
                                                              std::string const& prompt)>;

    struct ResearchOutcome
    {
        bool ok{ false };
        std::string sessionId;
        std::string state;
        std::size_t findingsRecorded{ 0 };
        std::vector<std::string> unavailableClis;
        std::vector<std::string> failedClis;
        std::vector<std::string> failureReasonsEn;
        std::string errorEn;
    };

    struct ResearchParseResult
    {
        bool ok{ false };
        bool unavailable{ false };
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
    // or kept verbatim. The product's English-only gate
    // (mayasaba::validation::ValidationRepairEngine::CheckEnglishProseOnly)
    // runs on the CLAIM and on each title, and on the unavailable reason.
    //
    // The finding this parser returns has producingCli, claimEn, sources,
    // freshnessUtc and verificationState set. Its session/project identity and
    // findingId need the request's session id, so ConductResearch completes
    // them (findingId = cliKey + ":" + sessionId). verificationState is always
    // UNVERIFIED here and every citation.verified is false: no fetch was
    // observed. freshnessUtc is the lexicographically latest non-empty
    // accessedAtUtc among the recorded (deduplicated) sources, else empty;
    // accessedAtUtc values are compared as recorded UTC text, not parsed.
    // Identical (pathOrUrl, sha256) sources are recorded once.
    // ------------------------------------------------------------------
    ResearchParseResult ParseResearchOutput(std::string_view cliKey, std::string const& output);

    // Conducts one assignment. Refuses before writing anything when a required
    // request identity is empty, the question fails the product's English-only
    // gate (mayasaba::validation::ValidationRepairEngine::CheckEnglishProseOnly,
    // the same gate a finding's CLAIM and titles pass), research is not
    // authorized, or no dispatcher is available (ok=false, errorEn says which).
    // Otherwise it saves the session as PLANNED then RUNNING, dispatches each
    // CLI once with its own prompt, saves every parsed finding, and saves the
    // final session state:
    // COMPLETE (three findings), PARTIAL (at least one) or BLOCKED (none).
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
