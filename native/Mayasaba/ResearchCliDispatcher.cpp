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

        // The CLI cannot research right now: nothing was launched.
        ResearchDispatch Unavailable(std::string const& cliKey, std::string reason)
        {
            ResearchDispatch dispatch;
            dispatch.ok = false;
            dispatch.unavailable = true;
            dispatch.errorEn = cliKey + ": " + std::move(reason);
            return dispatch;
        }

        // The request is refused for a reason that is not CLI availability.
        ResearchDispatch Refused(std::string const& cliKey, std::string reason)
        {
            ResearchDispatch dispatch;
            dispatch.ok = false;
            dispatch.unavailable = false;
            dispatch.errorEn = cliKey + ": " + std::move(reason);
            return dispatch;
        }
    }

    ResearchDispatcher MakeCliResearchDispatcher(ResearchCliTargets const& targets)
    {
        return [targets](std::string const& cliKey, std::string const& prompt)
        {
            std::optional<gateway::Cli> const cli = CliForKey(cliKey);
            if (!cli)
                return Refused(cliKey,
                    "This is not one of the three research CLIs (hermes, kilo-code, claude-code).");

            std::optional<gateway::Detection> const& detection =
                targets.detections[static_cast<std::size_t>(*cli)];
            if (!detection)
                return Unavailable(cliKey,
                    "No detection was supplied for this CLI, so its executable identity is unknown.");

            // A detection filed under the wrong CLI would launch one CLI's
            // executable for another CLI's key; refuse instead of trusting the
            // index alone.
            if (detection->cli != *cli)
                return Refused(cliKey,
                    "The supplied detection describes a different CLI, so it cannot authorize this invocation.");

            if (detection->readiness != gateway::Readiness::Ready)
            {
                std::string const readiness = WideToUtf8(gateway::ReadinessText(detection->readiness));
                std::string const reason = WideToUtf8(detection->reason);
                std::string message = "The CLI is not ready for research (observed " + readiness + ")";
                message += reason.empty() ? "." : ": " + reason;
                return Unavailable(cliKey, std::move(message));
            }

            if (!detection->pinned || detection->pinned->canonicalPath.empty())
                return Unavailable(cliKey,
                    "The CLI reports READY but records no pinned executable identity.");

            gateway::ExecutableIdentity const& identity = *detection->pinned;
            if (identity.sha256.empty())
                return Refused(cliKey,
                    "The pinned installation has no recorded SHA-256 identity, so a headless turn cannot be admitted.");

            adapters::InvocationRequest request;
            request.cli = *cli;
            request.operationProfile = adapters::OperationProfile::ChatReadOnly;
            request.workspaceWriteAuthorized = false;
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
            if (outcome.ok)
            {
                dispatch.output = outcome.responseText;
                dispatch.observedSessionRef = outcome.observedSessionRef;
                return dispatch;
            }

            dispatch.unavailable = false;
            if (!outcome.errorMessage.empty()) dispatch.errorEn = outcome.errorMessage;
            else if (outcome.cancelled) dispatch.errorEn = cliKey + ": The invocation was cancelled.";
            else if (outcome.timedOut) dispatch.errorEn = cliKey + ": The invocation exceeded its time budget.";
            else dispatch.errorEn = cliKey + ": The invocation did not succeed (exit code " +
                std::to_string(outcome.exitCode) + ").";
            return dispatch;
        };
    }
}
