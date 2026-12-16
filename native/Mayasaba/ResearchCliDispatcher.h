#pragma once
// Production research dispatcher: the ResearchDispatcher the application uses
// to send one frozen research question to one of the three CLIs.
//
// It maps a research CLI key to the gateway's observed installation, refuses
// when that CLI is absent, unpinned or not READY, and otherwise runs exactly one
// headless ChatReadOnly turn through the native adapter (CliAdapters.h), which
// routes the launch through the Local Execution Kernel. It opens no network
// path of its own, chooses no model or provider, and writes nothing: the
// research engine owns the durable records.
//
// This factory is a TRANSPORT, not an entry point. The engine drives it from
// inside an MCF-v2 outbox dispatch (ResearchEngine.h ConductResearch), so the
// prompt is persisted and receipted before this code runs and a usable reply is
// admitted before it is acknowledged. Calling it directly would bypass that
// durable record.
//
// It reports only what the adapter reports, including the native web-tool events
// the adapter observed in this CLI's own output (attributed to this CLI) and the
// adapter's statement of what the invoked protocol can expose. It never infers
// a fetch from a CLI's prose, and an empty event list carries the precise
// reason; see ObserveNativeWebToolProtocol (ResearchEngine.h).
//
// pch-free and WinUI-independent (AGENTS.md §3: the deterministic core stays
// testable without a window), and it executes no SQL.

#include "AgentGateway.h"
#include "ResearchEngine.h"

#include <array>
#include <chrono>
#include <optional>
#include <string>

namespace mayasaba::research
{
    // The gateway observations and the authorized invocation context for one
    // research run. `detections` is indexed by gateway::Cli. The caller
    // supplies the already authorized identities; this dispatcher neither
    // derives nor grants authority.
    struct ResearchCliTargets
    {
        std::array<std::optional<mayasaba::gateway::Detection>, mayasaba::gateway::kCliCount> detections;
        std::wstring projectRoot;
        std::wstring executionDirectory;
        std::string projectId;
        std::chrono::milliseconds perInvocationBudget{ 90000 };
    };

    // Returns a dispatcher over `targets`.
    //
    // For a canonical key ("hermes", "kilo-code", "claude-code"):
    // - an unknown key returns ok=false, unavailable=false and an English error;
    // - an absent detection, a CLI that is not READY, or a READY CLI with no
    //   pinned executable returns ok=false, unavailable=true and an English
    //   error carrying the observed reason;
    // - otherwise one headless turn is invoked with the pinned executable path
    //   and SHA-256, ChatReadOnly, no workspace write authorization, the
    //   targets' project root, execution directory and project identity, the
    //   prompt, and the per-invocation budget. On success the dispatcher returns
    //   the CLI's own response text and session reference; on failure it returns
    //   the adapter's English message (a cancelled or timed-out invocation keeps
    //   its own message) and never fabricates output.
    //
    // The returned std::function copies `targets`, so it outlives the caller's
    // value. InvokeHeadlessTurn may throw; the research engine records a thrown
    // dispatch as a failed CLI rather than filling it in.
    ResearchDispatcher MakeCliResearchDispatcher(ResearchCliTargets const& targets);
}
