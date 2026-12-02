#pragma once
// Layer 4: Native CLI Protocol Adapters (pch-free, WinUI-independent).
//
// Translates controller-issued project-scoped operations into headless,
// non-bypass CLI invocations routed exclusively through Local Execution Kernel
// (ExecutionKernel.h). Model, provider, and credential configuration remain
// strictly user-owned in each external CLI.

#include "AgentGateway.h"
#include "ExecutionKernel.h"

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace mayasaba::adapters
{
    enum class OperationProfile
    {
        ChatReadOnly = 0,
        RepoDiscoveryReadOnly,
        WorkspaceWrite,
        Unsupported
    };

    char const* OperationProfileText(OperationProfile) noexcept;

    struct InvocationRequest
    {
        gateway::Cli cli{ gateway::Cli::Hermes };
        OperationProfile operationProfile{ OperationProfile::ChatReadOnly };
        bool workspaceWriteAuthorized{ false };
        // OS-level confinement boundary; None is never admitted for agent profiles.
        kernel::ConfinementMode confinementMode{ kernel::ConfinementMode::RestrictedLowIntegrity };
        // When false, OS-level network denial is required (AppContainer only).
        bool allowNetwork{ true };
        std::vector<std::wstring> allowedReadRoots;
        std::vector<std::wstring> forbiddenPaths;
        std::wstring executablePath;
        std::string expectedSha256;
        std::wstring projectRoot;
        std::wstring executionDirectory;
        std::string projectId;
        std::string sessionRef;       // Optional prior CLI session ID to resume
        std::string prompt;           // UTF-8 prompt payload
        std::chrono::milliseconds wallClock{ 90000 };
        std::size_t maxCaptureBytes{ 256u << 10 };
        // Registered immediately after Kernel launch so explicit Stop cancels the tree.
        std::function<void(std::shared_ptr<kernel::Process> const&)> onProcessLaunched;
    };

    struct InvocationOutcome
    {
        bool ok{ false };
        bool cancelled{ false };
        bool timedOut{ false };
        std::string responseText;
        std::string observedSessionRef;
        std::string errorMessage;     // English diagnostic, free of credentials
        std::uint32_t exitCode{ 0 };
        std::uint32_t processId{ 0 };
        std::size_t peakTreeProcesses{ 0 };
        std::chrono::milliseconds elapsed{ 0 };
        kernel::ConfinementMode confinementApplied{ kernel::ConfinementMode::None };
        std::uint32_t effectiveIntegrityRid{ 0 };
        bool isRestrictedToken{ false };
        bool isAppContainer{ false };
    };

    struct SessionAdmissionCheck
    {
        bool admitted{ false };
        std::string observedCapabilities;
        std::string reasonEn;
    };

    // Validates project root, execution directory containment (rejecting
    // FILE_ATTRIBUTE_REPARSE_POINT inside the execution target), pinned SHA-256
    // identity, operation profile validity, OS confinement boundary proof, and
    // strict absence of forbidden bypass/model/provider flags.
    SessionAdmissionCheck VerifySessionAdmissionAndConfinement(
        gateway::Cli cli,
        std::wstring const& executablePath,
        std::string const& expectedSha256,
        std::wstring const& projectRoot,
        std::wstring const& executionDirectory,
        OperationProfile profile = OperationProfile::ChatReadOnly,
        kernel::ConfinementMode confinementMode = kernel::ConfinementMode::RestrictedLowIntegrity,
        bool allowNetwork = true);

    // Builds the controller-issued CLI argument string (without shell interpolation
    // or model/provider overrides) and verifies it contains no forbidden switches.
    bool BuildSafeArguments(
        gateway::Cli cli,
        std::wstring const& executionDirectory,
        std::string const& sessionRef,
        std::string const& prompt,
        std::wstring& argsOut,
        std::string& stdinOut,
        std::string& errorOut,
        OperationProfile profile = OperationProfile::ChatReadOnly);

    // Parses one CLI's native JSON / JSONL stdout + stderr into structured text,
    // session ID, and exact failure diagnostics. Pure helper for unit testing.
    InvocationOutcome ParseCliOutput(
        gateway::Cli cli,
        std::string const& stdoutBytes,
        std::string const& stderrBytes,
        std::uint32_t exitCode);

    // Launches the CLI through Local Execution Kernel under bounded limits and
    // parses its native JSON output. Never fabricates a reply on failure.
    InvocationOutcome InvokeHeadlessTurn(InvocationRequest const& request);
}
