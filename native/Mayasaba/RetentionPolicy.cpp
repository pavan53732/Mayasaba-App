#include "RetentionPolicy.h"

#include <utility>

namespace mayasaba::retention
{
    namespace
    {
        // The recorded 24-hour period is only known to be current when both the
        // recorded day and today are known and equal. A missing value is "not
        // observed", never "same day": the pass is then left to the store's gate.
        bool SameRecordedDay(Request const& request)
        {
            return request.lastEvaluationDay.has_value() && request.today.has_value() &&
                *request.lastEvaluationDay == *request.today;
        }

        bool BelowCapacityPressure(Request const& request)
        {
            return request.usagePercent.has_value() &&
                *request.usagePercent < kCapacityPressurePercent;
        }

        Decision Evaluate(std::string reason)
        {
            return Decision{Action::Evaluate, std::move(reason)};
        }

        Decision Skip(std::string reason)
        {
            return Decision{Action::Skip, std::move(reason)};
        }
    }

    Decision Decide(Request const& request)
    {
        // One pass at a time. A second pass started while one is running would
        // observe the same moment; the running pass records its own result
        // durably, so the duplicate is dropped rather than queued.
        if (request.evaluationRunning)
        {
            return Skip("Cleanup is deferred: a cleanup evaluation is already running.");
        }

        switch (request.trigger)
        {
        case Trigger::Startup:
            return Evaluate("Cleanup will evaluate: startup always evaluates.");

        case Trigger::Explicit:
            return Evaluate("Cleanup will evaluate: an explicit request always evaluates.");

        case Trigger::ChangedDay:
            if (SameRecordedDay(request))
            {
                return Skip("Cleanup is deferred: the current 24-hour period has already been evaluated.");
            }
            if (!request.lastEvaluationDay.has_value())
            {
                return Evaluate("Cleanup will evaluate: no prior evaluation day is recorded.");
            }
            if (!request.today.has_value())
            {
                return Evaluate("Cleanup will evaluate: today's day is not known here, so the store's own gate decides.");
            }
            return Evaluate("Cleanup will evaluate: the 24-hour period changed.");

        case Trigger::EightyPercent:
            if (BelowCapacityPressure(request))
            {
                return Skip("Cleanup is deferred: Mayasaba-managed storage is below 80% of its ceiling.");
            }
            if (!request.usagePercent.has_value())
            {
                return Evaluate("Cleanup will evaluate: managed usage is not known here, so the store's own gate decides.");
            }
            if (*request.usagePercent >= 100)
            {
                return Evaluate("Cleanup will evaluate: Mayasaba-managed storage is at or above its ceiling.");
            }
            return Evaluate("Cleanup will evaluate: Mayasaba-managed storage is at or above 80% of its ceiling.");

        case Trigger::Periodic:
        {
            bool const dayDue = !SameRecordedDay(request);
            bool const capacityDue = !BelowCapacityPressure(request);
            if (!dayDue && !capacityDue)
            {
                return Skip("Cleanup is deferred: the current 24-hour period has already been evaluated and Mayasaba-managed storage is below 80% of its ceiling.");
            }
            if (dayDue && capacityDue)
            {
                return Evaluate("Cleanup will evaluate: the 24-hour period may have changed and capacity pressure may apply.");
            }
            return dayDue
                ? Evaluate("Cleanup will evaluate: the 24-hour period may have changed.")
                : Evaluate("Cleanup will evaluate: Mayasaba-managed storage is at or above 80% of its ceiling.");
        }
        }

        // Unreachable for a registered trigger; fail closed rather than invent a pass.
        return Skip("Cleanup is deferred: an unregistered trigger decided nothing.");
    }
}
