#pragma once
// Layer 2/5/6 Coordinator: Project-scoped session admission, Start/Stop hold,
// and bounded three-agent conversational turn execution (pch-free, WinUI-independent).
//
// Invariants enforced:
// - Explicit Start is scoped per project and per application run.
// - Admission is not a launch: an admitted session is STARTING until a turn
//   actually launches its CLI and observes the native handshake, and only then
//   IDLE. No session is reported running without that observation.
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
#include "McfDispatcher.h"
#include "ProjectService.h"
#include "Storage.h"

#include <array>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace mayasaba::orchestrator
{
    enum class ControlDirective
    {
        None = 0,
        Start,
        Pause,
        Resume,
        Stop,
    };

    // Exact case-insensitive, whitespace-trimmed standalone alias recognition
    // per C06 D1 (`/start`, `/pause`, `/resume`, `/stop`). Mixed text or any
    // contribution with attachments returns ControlDirective::None.
    ControlDirective ParseControlDirective(std::string_view text, bool hasAttachments = false);
    bool IsControlOnlyContribution(std::string_view text, bool hasAttachments = false);
    bool IsControlOnlyContribution(Contribution const& contribution);

    struct StartOutcome
    {
        bool ok{ false };
        std::vector<AgentSessionRecord> sessions;
        std::string summaryEn;
        std::string blockedCli;
        std::string failureReasonEn;
    };

    struct PauseOutcome
    {
        bool ok{ false };
        std::vector<AgentSessionRecord> sessions;
        std::string summaryEn;
    };

    struct ResumeOutcome
    {
        bool ok{ false };
        std::vector<AgentSessionRecord> sessions;
        std::string summaryEn;
        std::string failureReasonEn;
    };

    struct RevalidationOutcome
    {
        bool valid{ false };
        bool paused{ false };
        std::vector<AgentSessionRecord> sessions;
        std::string reasonEn;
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
        bool paused{ false };
        bool waitingForStart{ false };
        bool isControlOnly{ false };
        ChatTurnRecord turn;
        std::optional<ConsolidatedChatReplyRecord> reply;
        std::string statusEn;
        std::string blockedReasonEn;
    };

    class TurnOrchestrator final
    {
    public:
        // `dispatcherPolicy` bounds and paces the MCF-v2 delivery of every CLI
        // prompt this orchestrator sends; the default is the C06 schedule.
        explicit TurnOrchestrator(Storage& storage, mcf::DispatcherPolicy dispatcherPolicy = {});
        ~TurnOrchestrator();

        TurnOrchestrator(TurnOrchestrator const&) = delete;
        TurnOrchestrator& operator=(TurnOrchestrator const&) = delete;

        // Returns true if ExplicitStart succeeded for this project in this app run
        // and no ExplicitStop or revocation has intervened.
        bool IsProjectStarted(std::string const& projectId) const;

        // Returns true if the started project is currently paused via ExplicitPause.
        bool IsProjectPaused(std::string const& projectId) const;

        // Reconciles any active/in-flight session rows from a prior crashed/closed app
        // run and clears in-memory Start/Pause permission. Must be called at app launch.
        std::size_t ReconcileOnLaunch();

        // Explicit Start for a project: validates project open, verified CLI pins,
        // confinement & adapter admission, and records the admitted project-scoped
        // sessions as C08 `STARTING` (launch intent committed, no launch observed).
        // `IDLE` is recorded only later, when a turn actually launches a CLI and
        // observes its native handshake. Never reopens a closed project and never
        // starts another project.
        //
        // A prior session recorded `UNKNOWN`, `PAUSING` or `STOPPING` refuses the
        // Start and preserves its row: C08 #2 forbids restart or reuse until an
        // owning reconciliation establishes the prior process tree's outcome, or
        // Handoff #9 replaces the session. That refusal writes nothing and grants
        // no permission, so it cannot leave a wedge behind.
        StartOutcome ExplicitStart(
            std::string const& projectId,
            std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections);

        // Explicit Pause for a started project: holds further turn dispatches and
        // transitions IDLE sessions to PAUSED without cancelling Stop-style trees or
        // setting stop_hold.
        PauseOutcome ExplicitPause(std::string const& projectId);

        // Explicit Resume for a paused project: revalidates sessions and transitions
        // PAUSED sessions back to IDLE.
        ResumeOutcome ExplicitResume(
            std::string const& projectId,
            std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections);

        // Revalidates an already-started project's sessions (open project, zero
        // stop_hold, current epoch, matching pin SHA & path, and ChatReadOnly profile
        // confinement) before reusing them (e.g. on A -> B -> A return). An admitted
        // session whose launch was never observed stays `STARTING`: revalidation
        // re-proves admission but never upgrades it to `IDLE`. Any unsafe/stale
        // condition revokes Start permission for `projectId`.
        RevalidationOutcome RevalidateProjectSessions(
            std::string const& projectId,
            std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections);

        // Computes SwitchObservation from live orchestrator state and durable
        // session rows. `Unknown` is returned whenever isolation or effect
        // cessation cannot be proven: an active process, an in-flight turn, a
        // STARTING/BUSY/PAUSING/STOPPING/UNKNOWN row, a stop hold, a session
        // without this run's Start permission, or a workspace that does not
        // match the bound root. Project service refuses an `Unknown` switch, so
        // the old project stays active. `UNKNOWN` rows are resolved only by a
        // completed reconciliation (a settled STOPPED/FAILED/RETIRED record) or
        // Handoff #9, never by switching or by a blind Start.
        SwitchObservation EvaluateSwitchObservation(
            std::string const& activeProjectId,
            bool turnRunInFlight = false) const;

        // Explicit Stop for a project: immediately cancels active child process trees,
        // revokes Start permission for this project, sets durable stop_hold, and marks
        // any in-flight turn STOPPED.
        StopOutcome ExplicitStop(std::string const& projectId);

        // Allocates a ChatTurn for reply-eligible contributions; returns std::nullopt
        // for control-only contributions so they create no chat_turns row and consume
        // no writer ordinal.
        std::optional<ChatTurnRecord> TryAllocateTurnForContribution(
            std::string const& projectId,
            Contribution const& contribution);

        // Ensures a reply-eligible contribution has a deterministic project-local
        // ChatTurn allocated (without running CLIs yet). Throws on control-only input.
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
        mcf::DispatcherPolicy dispatcherPolicy_;
        mutable std::mutex mutex_;
        std::set<std::string> startedProjects_;
        std::set<std::string> pausedProjects_;
        std::vector<std::pair<std::string, std::shared_ptr<kernel::Process>>> activeProcesses_;

        void RegisterActiveProcess(std::string const& projectId, std::shared_ptr<kernel::Process> const& proc);
        void UnregisterActiveProcess(std::string const& projectId, kernel::Process const* proc);
        bool IsStopRequestedOrRevoked(std::string const& projectId) const;
        void RevokeProjectPermission(std::string const& projectId, std::string const& reason);
    };
}
