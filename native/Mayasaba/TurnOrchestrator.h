#pragma once
// Layer 2/5/6 Coordinator: Project-scoped session admission, Start/Stop hold,
// and bounded three-agent conversational turn execution (pch-free, WinUI-independent).
//
// Invariants enforced:
// - Explicit Start is scoped per project and per application run.
// - Explicit Stop cancels active ExecutionKernel process trees and sets stop_hold.
// - Three independent responses are collected in isolation before disclosure.
// - Writer rotates deterministically as (project-local turn ordinal % 3):
//   0 = Hermes Agent CLI, 1 = Kilo Code CLI, 2 = Claude Code CLI.
// - Both non-writer peers must review and approve the exact final draft digest
//   (at most 1 revision when a blocking objection is raised).
// - All accepted agent outputs must pass the fail-closed English prose gate.
// - Never falls back to 1 or 2 agents and never fabricates agent activity.

#include "AgentGateway.h"
#include "CliAdapters.h"
#include "Storage.h"

#include <array>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace mayasaba::orchestrator
{
    struct StartOutcome
    {
        bool ok{ false };
        std::vector<AgentSessionRecord> sessions;
        std::string summaryEn;
        std::string blockedCli;
        std::string failureReasonEn;
    };

    struct StopOutcome
    {
        bool ok{ false };
        std::size_t cancelledTrees{ 0 };
        std::string summaryEn;
    };

    struct TurnOutcome
    {
        bool completed{ false };
        bool stopped{ false };
        bool waitingForStart{ false };
        ChatTurnRecord turn;
        std::optional<ConsolidatedChatReplyRecord> reply;
        std::string statusEn;
        std::string blockedReasonEn;
    };

    class TurnOrchestrator final
    {
    public:
        explicit TurnOrchestrator(Storage& storage);
        ~TurnOrchestrator();

        TurnOrchestrator(TurnOrchestrator const&) = delete;
        TurnOrchestrator& operator=(TurnOrchestrator const&) = delete;

        // Returns true if ExplicitStart succeeded for this project in this app run
        // and no ExplicitStop has intervened.
        bool IsProjectStarted(std::string const& projectId) const;

        // Reconciles any active/in-flight session rows from a prior crashed/closed app
        // run and clears in-memory Start permission. Must be called at app launch.
        std::size_t ReconcileOnLaunch();

        // Explicit Start for a project: validates project open, verified CLI pins,
        // confinement & adapter admission, and creates IDLE project-scoped sessions.
        // Never reopens a closed project and never starts another project.
        StartOutcome ExplicitStart(
            std::string const& projectId,
            std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections);

        // Explicit Stop for a project: immediately cancels active child process trees,
        // revokes Start permission for this project, sets durable stop_hold, and marks
        // any in-flight turn STOPPED.
        StopOutcome ExplicitStop(std::string const& projectId);

        // Ensures a reply-eligible contribution has a deterministic project-local
        // ChatTurn allocated (without running CLIs yet). Safe before Start.
        ChatTurnRecord EnsureTurnAllocated(
            std::string const& projectId,
            Contribution const& contribution);

        // Executes (or resumes) the full 3-agent turn for `contribution`:
        // 3 independent responses -> rotating writer draft -> 2 exact-digest peer
        // reviews (<= 1 revision) -> 1 durable ConsolidatedChatReply.
        TurnOutcome ExecuteTurn(
            std::string const& projectId,
            Contribution const& contribution,
            std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections,
            std::chrono::milliseconds perInvocationBudget = std::chrono::milliseconds(90000));

        // Deterministic context digest helper exposed for tests.
        static std::string ComputeTurnContextDigest(
            ProjectRecord const& project,
            Contribution const& contribution);

    private:
        Storage& storage_;
        mutable std::mutex mutex_;
        std::set<std::string> startedProjects_;
        std::vector<std::pair<std::string, std::shared_ptr<kernel::Process>>> activeProcesses_;

        void RegisterActiveProcess(std::string const& projectId, std::shared_ptr<kernel::Process> const& proc);
        void UnregisterActiveProcess(std::string const& projectId, kernel::Process const* proc);
        bool IsStopRequestedOrRevoked(std::string const& projectId) const;
    };
}
