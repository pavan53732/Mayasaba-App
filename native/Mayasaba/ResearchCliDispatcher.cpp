#include "ResearchCliDispatcher.h"

#include "CliAdapters.h"

#include <windows.h>

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace mayasaba::research
{
    namespace
    {
        namespace gateway = mayasaba::gateway;
        namespace adapters = mayasaba::adapters;

        std::string WideToUtf8(std::wstring_view value)
        {
            if (value.empty()) return {};
            int const needed = WideCharToMultiByte(CP_UTF8, 0, value.data(),
                static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
            if (needed <= 0) return {};
            std::string out(static_cast<std::size_t>(needed), '\0');
            WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                out.data(), needed, nullptr, nullptr);
            return out;
        }

        // The canonical keys are gateway::CliKey's own values, so this mapping
        // cannot drift from the rest of the product.
        std::optional<gateway::Cli> CliForKey(std::string const& key)
        {
            for (int i = 0; i < gateway::kCliCount; ++i)
            {
                gateway::Cli const cli = static_cast<gateway::Cli>(i);
                if (key == gateway::CliKey(cli)) return cli;
            }
            return std::nullopt;
        }

        // The CLI cannot research right now: nothing was launched. The reason is
        // returned without a CLI prefix; the engine records the per-CLI reason
        // once, and prefixes it exactly once.
        ResearchDispatch Unavailable(std::string reason)
        {
            ResearchDispatch dispatch;
            dispatch.ok = false;
            dispatch.unavailable = true;
            dispatch.errorEn = std::move(reason);
            return dispatch;
        }

        // The request is refused for a reason that is not CLI availability.
        ResearchDispatch Refused(std::string reason)
        {
            ResearchDispatch dispatch;
            dispatch.ok = false;
            dispatch.unavailable = false;
            dispatch.errorEn = std::move(reason);
            return dispatch;
        }
    }

    ResearchDispatcher MakeCliResearchDispatcher(ResearchCliTargets const& targets)
    {
        return [targets](std::string const& cliKey, std::string const& prompt)
        {
            std::optional<gateway::Cli> const cli = CliForKey(cliKey);
            if (!cli)
                return Refused(
                    "This is not one of the three research CLIs (hermes, kilo-code, claude-code).");

            std::optional<gateway::Detection> const& detection =
                targets.detections[static_cast<std::size_t>(*cli)];
            if (!detection)
                return Unavailable(
                    "No detection was supplied for this CLI, so its executable identity is unknown.");

            // A detection filed under the wrong CLI would launch one CLI's
            // executable for another CLI's key; refuse instead of trusting the
            // index alone.
            if (detection->cli != *cli)
                return Refused(
                    "The supplied detection describes a different CLI, so it cannot authorize this invocation.");

            if (detection->readiness != gateway::Readiness::Ready)
            {
                std::string const readiness = WideToUtf8(gateway::ReadinessText(detection->readiness));
                std::string const reason = WideToUtf8(detection->reason);
                std::string message = "The CLI is not ready for research (observed " + readiness + ")";
                message += reason.empty() ? "." : ": " + reason;
                return Unavailable(std::move(message));
            }

            // A READY CLI with no usable pinned identity cannot be admitted;
            // both halves of that condition are classified the same way.
            if (!detection->pinned || detection->pinned->canonicalPath.empty() ||
                detection->pinned->sha256.empty())
                return Unavailable(
                    "The CLI reports READY but records no usable pinned executable identity (canonical path and SHA-256 are both required).");

            gateway::ExecutableIdentity const& identity = *detection->pinned;
            // The pinned identity carries its own CLI. A detection whose pinned
            // executable belongs to another CLI would launch that executable
            // with this CLI's arguments.
            if (identity.cli != *cli)
                return Refused(
                    "The pinned executable identity describes a different CLI, so it cannot authorize this invocation.");

            adapters::InvocationRequest request;
            request.cli = *cli;
            request.operationProfile = adapters::OperationProfile::ChatReadOnly;
            request.workspaceWriteAuthorized = false;
            // Stated explicitly rather than inherited from a struct default:
            // research reads the repository and may use the CLI's own configured
            // read-only web tools. The adapter decides the posture (unconfined by
            // default, confined only under MAYASABA_STRICT_CONFINEMENT=1) and
            // records what actually ran.
            request.confinementMode = kernel::ConfinementMode::RestrictedLowIntegrity;
            request.allowNetwork = true;
            request.executablePath = identity.canonicalPath;
            request.expectedSha256 = identity.sha256;
            request.projectRoot = targets.projectRoot;
            request.executionDirectory = targets.executionDirectory;
            request.projectId = targets.projectId;
            request.prompt = prompt;
            request.wallClock = targets.perInvocationBudget;

            adapters::InvocationOutcome const outcome = adapters::InvokeHeadlessTurn(request);

            ResearchDispatch dispatch;
            dispatch.ok = outcome.ok;
            // Carried even on failure: an explicit Stop and a wall-clock
            // timeout are different terminal dispositions, and the durable
            // MCF attempt record must not merge them into one.
            dispatch.cancelled = outcome.cancelled;
            dispatch.timedOut = outcome.timedOut;
            // What this CLI's invoked protocol can expose, in the adapter's own
            // words, so an empty event list is never ambiguous.
            dispatch.nativeWebToolReasonEn = outcome.nativeWebTools.reasonEn;
            // Native events observed in this CLI's own output, attributed to it
            // here. They are evidence only of what the adapter recorded: a
            // snippet never becomes a page and no digest is invented.
            for (auto const& observed : outcome.webToolEvents)
            {
                ResearchToolEvent event;
                event.kind = observed.kind == adapters::NativeWebToolEventKind::FetchedPage
                    ? ResearchToolEventKind::FetchedPage
                    : ResearchToolEventKind::SearchSnippet;
                event.cliKey = cliKey;
                event.query = observed.query;
                event.url = observed.url;
                event.contentSha256 = observed.contentSha256;
                event.nativeToolResultId = observed.nativeToolResultId;
                event.observedAtUtc = observed.observedAtUtc;
                dispatch.observedToolEvents.push_back(std::move(event));
            }
            if (outcome.ok)
            {
                dispatch.output = outcome.responseText;
                dispatch.observedSessionRef = outcome.observedSessionRef;
                return dispatch;
            }

            dispatch.unavailable = false;
            if (!outcome.errorMessage.empty()) dispatch.errorEn = outcome.errorMessage;
            else if (outcome.cancelled) dispatch.errorEn = "The invocation was cancelled.";
            else if (outcome.timedOut) dispatch.errorEn = "The invocation exceeded its time budget.";
            else dispatch.errorEn = "The invocation did not succeed (exit code " +
                std::to_string(outcome.exitCode) + ").";
            return dispatch;
        };
    }
}
