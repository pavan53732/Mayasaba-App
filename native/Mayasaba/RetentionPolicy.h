#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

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

    // ---- optional closed-project history retention ----
    //
    // Preservation is the default. Authoritative history may expire only under an
    // explicit per-project opt-in, and the clock starts at the later of the durable
    // closure commit and the opt-in commit - never retroactively. This is the
    // decision table only: it never deletes, and an observation it does not have
    // (an unknown clock start) never authorizes a warning or a retirement.
    inline constexpr std::uint32_t kHistoryRetentionDays = 365;
    inline constexpr std::uint32_t kHistoryWarningThirtyDays = 30;
    inline constexpr std::uint32_t kHistoryWarningSevenDays = 7;

    enum class HistoryWarningStage
    {
        None = 0,
        ThirtyDay = 1,
        SevenDay = 2,
        Eligible = 3
    };

    struct HistoryRequest
    {
        bool optedIn{false};
        bool projectClosed{false};
        // Whole days elapsed since max(closure commit, opt-in commit). Empty when the
        // clock start cannot be established.
        std::optional<std::uint32_t> daysOnClock;
        HistoryWarningStage lastWarning{HistoryWarningStage::None};
        // A protected dependency (pending question or approval, active lease,
        // unresolved operation, recovery record, current acceptance evidence) still
        // depends on this history.
        bool protectedDependencies{false};
        bool retirementRunning{false};
        bool alreadyRetired{false};
    };

    struct HistoryDecision
    {
        // Evaluate means "act": either record a warning or retire. Skip means nothing
        // is due, and `reasonEn` says which rule decided.
        Action action{Action::Skip};
        HistoryWarningStage warning{HistoryWarningStage::None};
        bool retire{false};
        std::string reasonEn;
    };

    // Deterministic and total: every request produces exactly one decision.
    //
    // Defined inline in the header on purpose. Storage.cpp calls it, and several
    // native test projects compile Storage.cpp without linking RetentionPolicy.cpp;
    // an out-of-line symbol would break those links for a pure decision table that
    // has no state. The cleanup-trigger `Decide` above stays out of line because
    // every project that needs it already links this translation unit.
    inline HistoryDecision DecideHistory(HistoryRequest const& request)
    {
        auto skip = [](HistoryWarningStage warning, std::string reason)
        {
            return HistoryDecision{Action::Skip, warning, false, std::move(reason)};
        };
        auto act = [](HistoryWarningStage warning, bool retire, std::string reason)
        {
            return HistoryDecision{Action::Evaluate, warning, retire, std::move(reason)};
        };
        auto warningBefore = [](HistoryWarningStage recorded, HistoryWarningStage wanted)
        {
            return static_cast<int>(recorded) < static_cast<int>(wanted);
        };

        if (request.alreadyRetired)
        {
            return skip(HistoryWarningStage::Eligible,
                "Project history was already retired under this policy; nothing further is due.");
        }
        if (request.retirementRunning)
        {
            return skip(request.lastWarning,
                "Project history retirement is already running; a second pass would observe the same moment.");
        }
        if (!request.optedIn)
        {
            return skip(HistoryWarningStage::None,
                "Project history is preserved: no per-project retention opt-in is recorded. Preservation is the default.");
        }
        if (!request.projectClosed)
        {
            return skip(request.lastWarning,
                "The retention clock does not run for an open project: closure is the earlier boundary of the clock.");
        }
        if (!request.daysOnClock.has_value())
        {
            return skip(request.lastWarning,
                "The retention clock start could not be established, so no warning or retirement is due.");
        }

        std::uint32_t const days = *request.daysOnClock;
        std::uint32_t const remaining = days >= kHistoryRetentionDays ? 0 : kHistoryRetentionDays - days;

        if (remaining == 0)
        {
            if (request.protectedDependencies)
            {
                return skip(HistoryWarningStage::Eligible,
                    "Project history is past its retention period, but protected dependencies remain: "
                    "pending questions or approvals, active or recovery state, or evidence for a current claim. "
                    "Nothing is retired.");
            }
            return act(HistoryWarningStage::Eligible, true,
                "Project history is past its 365-day retention period and no protected dependency remains; retirement may proceed.");
        }
        if (remaining <= kHistoryWarningSevenDays && warningBefore(request.lastWarning, HistoryWarningStage::SevenDay))
        {
            return act(HistoryWarningStage::SevenDay, false,
                "Seven-day warning: project history becomes eligible for retirement in " +
                std::to_string(remaining) + " day(s) under the recorded opt-in.");
        }
        if (remaining <= kHistoryWarningThirtyDays && warningBefore(request.lastWarning, HistoryWarningStage::ThirtyDay))
        {
            return act(HistoryWarningStage::ThirtyDay, false,
                "Thirty-day warning: project history becomes eligible for retirement in " +
                std::to_string(remaining) + " day(s) under the recorded opt-in.");
        }
        return skip(request.lastWarning,
            "No warning or retirement is due: project history remains preserved inside its retention period.");
    }
}
