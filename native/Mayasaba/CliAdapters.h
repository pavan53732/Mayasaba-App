#pragma once
// Layer 4: Native CLI Protocol Adapters (pch-free, WinUI-independent).
//
// Translates controller-issued project-scoped operations into headless,
// non-bypass CLI invocations routed exclusively through Local Execution Kernel
// (ExecutionKernel.h). Model, provider, and credential configuration remain
// strictly user-owned in each external CLI.

#include "AgentGateway.h"
#include "ExecutionKernel.h"
#include "PolicyEngine.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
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

    // Bounds on native web-tool event capture. A CLI's output is already bounded
    // by maxCaptureBytes; these bound what is retained from it, so one long
    // research turn cannot turn into unbounded memory or a huge inherited record.
    constexpr std::size_t kMaxNativeWebToolEvents = 16;
    constexpr std::size_t kMaxNativeWebToolUrlBytes = 2048;
    constexpr std::size_t kMaxNativeWebToolQueryBytes = 1024;
    constexpr std::size_t kMaxNativeWebToolResultIdBytes = 200;

    // One native web-tool event the adapter observed in a CLI's own
    // machine-readable output record.
    //
    // This is a controller observation of the CLI's protocol record, never the
    // model's prose about what it did: a sentence claiming a fetch produces no
    // event. A SEARCH event is a result snippet and carries no content digest,
    // because a snippet is not the page. A FETCH event names the URL a native
    // extract/fetch tool actually retrieved and the SHA-256 of the content bytes
    // observed in that tool result; `contentBytes` says how many bytes were
    // hashed so a digest of truncated content is not mistaken for a digest of a
    // whole page. `nativeToolResultId` is the CLI's own result identity, so an
    // event stays traceable to the record it came from.
    enum class NativeWebToolEventKind
    {
        SearchSnippet = 0,
        FetchedPage
    };

    struct NativeWebToolEvent
    {
        NativeWebToolEventKind kind{ NativeWebToolEventKind::SearchSnippet };
        std::string url;
        std::string query;             // search query, when the tool reported one
        std::string contentSha256;      // lowercase hex of observed fetched bytes; empty for a snippet
        std::size_t contentBytes{ 0 };  // bytes hashed for contentSha256
        std::string nativeToolResultId;
        std::string observedAtUtc;     // the CLI record's own timestamp, ISO-8601 UTC, or empty
    };

    // What one CLI's invoked output protocol can expose about native web tools.
    //
    // A statement about the protocol, not a probe of the CLI's configured
    // backend: a protocol that can expose the event may still produce none in a
    // turn where no web tool ran. `reasonEn` always says which case applies.
    struct NativeWebToolObservation
    {
        bool searchEventsExposed{ false };
        bool fetchEventsExposed{ false };
        // Web-tool records that produced no event: the retention bound was
        // reached, the payload was unreadable (e.g. truncated by the CLI's own
        // output cap) or a digest could not be computed. Reported rather than
        // silently dropped.
        std::size_t eventsDroppedAtBound{ 0 };
        std::size_t resultsUnreadable{ 0 };
        std::string reasonEn;
    };

    struct InvocationOutcome
    {
        bool ok{ false };
        bool cancelled{ false };
        bool timedOut{ false };
        std::string responseText;
        // Native web-tool events observed in this invocation's own output
        // stream, bounded by kMaxNativeWebToolEvents, and what the invoked
        // protocol can expose. An empty list verifies nothing.
        std::vector<NativeWebToolEvent> webToolEvents;
        NativeWebToolObservation nativeWebTools;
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
        // Recorded observation of the confinement the kernel actually applied.
        // Present only after the kernel verified the launched child's token
        // before resuming it; absent means the invocation has no proof and must
        // not be reported as confined. It is not proof of effectiveness (I3).
        std::optional<policy::ConfinementProof> confinementProof;
    };

    struct SessionAdmissionCheck
    {
        bool admitted{ false };
        std::string observedCapabilities;
        std::string reasonEn;
        // Never populated by admission: admission runs before any process exists,
        // so it can validate the requested mechanism but cannot observe it. It is
        // present so "admission does not claim proof" is checkable rather than prose.
        std::optional<policy::ConfinementProof> confinementProof;
    };

    // Validates project root, execution directory containment (rejecting
    // FILE_ATTRIBUTE_REPARSE_POINT inside the execution target), pinned SHA-256
    // identity, the requested confinement mechanism's admissibility, operation
    // profile validity, and strict absence of forbidden bypass/model/provider
    // flags. It cannot prove confinement: no process exists yet, so the applied
    // mode is observed by the kernel at launch and returned as
    // InvocationOutcome::confinementProof. It is never proof of effectiveness (I3).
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

    // What this CLI's invoked output protocol can expose about native web
    // tools, and the precise reason when it exposes none. It is the single
    // source of that statement: ParseCliOutput attaches the same observation to
    // every outcome, and the research engine reads it rather than restating the
    // protocol in a second place.
    NativeWebToolObservation ObserveNativeWebToolProtocol(gateway::Cli cli);

    // Parses one CLI's native JSON / JSONL stdout + stderr into structured text,
    // session ID, exact failure diagnostics, and any bounded native web-tool
    // events the protocol exposes. Pure helper for unit testing.
    InvocationOutcome ParseCliOutput(
        gateway::Cli cli,
        std::string const& stdoutBytes,
        std::string const& stderrBytes,
        std::uint32_t exitCode);

    // The one machine-readable plan-application line a CLI may emit:
    //   MAYASABA_PLAN_APPLICATION {"nonce":"...","barrierId":"...","epoch":0,
    //     "graphRevision":0,"planDigest":"...","contextDigest":"...",
    //     "missing":[],"rejected":[]}
    //
    // Parsing is strict and never guesses. `sentinelPresent` is true only when
    // exactly one sentinel line is present, its payload is a JSON object with
    // exactly the eight registered keys, each has the registered type, no key is
    // repeated and nothing follows the object. Zero lines, several lines,
    // malformed or non-JSON payloads leave `sentinelPresent` false; several lines
    // also set `sentinelAmbiguous`. A caller must treat every such result as
    // ACK-only.
    struct PlanApplicationSentinel
    {
        bool sentinelPresent{ false };
        bool sentinelAmbiguous{ false };
        std::string nonce;
        std::string barrierId;
        std::string epoch;         // canonical decimal text of the echoed number
        std::string graphRevision; // canonical decimal text of the echoed number
        std::string planDigest;
        std::string contextDigest;
        std::vector<std::string> missing;
        std::vector<std::string> rejected;
        std::string parseErrorEn;
    };

    PlanApplicationSentinel ParsePlanApplicationSentinel(std::string const& responseText);

    // Launches the CLI through Local Execution Kernel under bounded limits and
    // parses its native JSON output. Never fabricates a reply on failure.
    InvocationOutcome InvokeHeadlessTurn(InvocationRequest const& request);
}
