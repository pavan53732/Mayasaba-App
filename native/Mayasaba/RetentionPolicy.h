#pragma once

#include <cstdint>
#include <optional>
#include <string>

// Pure scheduling policy for the R05 retention/cleanup loop.
//
// Storage owns the store observations (the recorded evaluation day and the
// managed-byte ledger) and self-gates EvaluateCleanup on them. This header owns
// only the *decision*: given the trigger, whatever observations the caller can
// supply, and whether a pass is already running, should one maintenance pass
// run? Keeping it pure - no IO, no clock, no store access - makes the whole
// decision table testable without a window or a database, and keeps the rule
// out of a coroutine where it could not be regression-tested.
//
// It never authorizes deletion. Reclamation remains a separate, explicit
// Storage operation that re-verifies every candidate's references immediately
// before removing it.
namespace mayasaba::retention
{
    // The 80% capacity-pressure boundary, in one place so the policy and its
    // tests cannot drift. Exactly 80% is pressure, matching Storage's
    // `managed * 10 < ceiling * 8` refusal of the trigger.
    inline constexpr std::uint32_t kCapacityPressurePercent = 80;

    // Why a maintenance pass was requested. The first four mirror the triggers
    // Storage::EvaluateCleanup understands; Periodic is the scheduler's
    // combined "changed day or capacity pressure" timer pass.
    enum class Trigger
    {
        Startup,
        ChangedDay,
        EightyPercent,
        Periodic,
        Explicit
    };

    // Everything the decision needs, supplied by the caller. An observation the
    // caller does not have is left empty rather than guessed: an unknown input
    // never suppresses a pass, because the store's own trigger gate remains
    // authoritative and decides with the real values.
    struct Request
    {
        Trigger trigger{Trigger::Periodic};
        // Day key (YYYY-MM-DD) of the last recorded cleanup evaluation, when known.
        std::optional<std::string> lastEvaluationDay;
        // Today's day key, when known. Only compared when both day values are known.
        std::optional<std::string> today;
        // Mayasaba-managed storage as a whole percent of the effective ceiling,
        // truncated toward zero so 80 means at least 80%. When known, the policy
        // applies Storage's exact boundary: exactly 80% is pressure.
        std::optional<std::uint32_t> usagePercent;
        // Whether a cleanup evaluation is already running in this application.
        bool evaluationRunning{false};
    };

    enum class Action
    {
        Evaluate,
        Skip
    };

    struct Decision
    {
        Action action{Action::Evaluate};
        // A short English explanation for a diagnostic trace. It states the rule
        // that decided, never a claim about what an evaluation found.
        std::string reasonEn;
    };

    // Decides whether one maintenance pass should run. Deterministic and total:
    // every Request produces exactly one Decision with a reason.
    Decision Decide(Request const& request);
}
