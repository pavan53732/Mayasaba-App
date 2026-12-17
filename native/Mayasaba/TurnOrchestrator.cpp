#include "TurnOrchestrator.h"
#include "CanonicalJson.h"
#include "NativeIds.h"
#include "Sha256Hex.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace mayasaba::orchestrator
{
    // The Agent Session state vocabulary is owned by the Agent Gateway
    // (AgentGateway.h). These bring the registered names into this file's scope
    // without redefining them.
    using gateway::IsSessionAdmittedNotLaunched;
    using gateway::kAdmittedNotLaunchedReason;
    using gateway::kSessionStateBusy;
    using gateway::kSessionStateFailed;
    using gateway::kSessionStateIdle;
    using gateway::kSessionStatePaused;
    using gateway::kSessionStateStarting;
    using gateway::kSessionStateStopped;
    using gateway::kSessionStateUnknown;

    namespace
    {
        std::wstring Utf8ToWide(std::string_view value)
        {
            if (value.empty()) return {};
            int const needed = MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
            if (needed <= 0) return {};
            std::wstring out(static_cast<std::size_t>(needed), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), out.data(), needed);
            return out;
        }

        std::string WideToUtf8(std::wstring_view value)
        {
            if (value.empty()) return {};
            int const needed = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                nullptr, 0, nullptr, nullptr);
            if (needed <= 0) return {};
            std::string out(static_cast<std::size_t>(needed), '\0');
            WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                out.data(), needed, nullptr, nullptr);
            return out;
        }

        std::string JsonEscape(std::string_view value)
        {
            std::string out = "\"";
            for (unsigned char c : value)
            {
                switch (c)
                {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20)
                    {
                        char buf[8]{};
                        snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                        out += buf;
                    }
                    else
                    {
                        out.push_back(static_cast<char>(c));
                    }
                    break;
                }
            }
            out.push_back('"');
            return out;
        }

        std::string Sha256Utf8(std::string_view input)
        {
            return mayasaba::Sha256Hex(input).value_or(std::string{});
        }

        gateway::Cli CliFromKey(std::string const& key)
        {
            if (key == "hermes") return gateway::Cli::Hermes;
            if (key == "kilo-code") return gateway::Cli::KiloCode;
            return gateway::Cli::ClaudeCode;
        }

        std::string DisplayNameUtf8(gateway::Cli cli)
        {
            return WideToUtf8(gateway::CliDisplayName(cli));
        }

        std::vector<std::string> AllowedTechnicalTokens(
            ProjectRecord const& project,
            Contribution const& contribution)
        {
            std::vector<std::string> tokens{
                "hermes", "kilo-code", "claude-code",
                "Hermes", "Kilo", "Claude",
                project.id, project.displayName, project.canonicalPath,
                contribution.submissionId
            };
            // Add whitespace/punctuation-delimited words from displayName so project names pass D6
            std::string tok;
            for (char c : project.displayName)
            {
                if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_')
                {
                    tok.push_back(c);
                }
                else if (!tok.empty())
                {
                    tokens.push_back(tok);
                    tok.clear();
                }
            }
            if (!tok.empty()) tokens.push_back(tok);
            return tokens;
        }

        // Strict deterministic parser for peer review JSON response.
        struct ParsedReview
        {
            bool valid{ false };
            bool approved{ false };
            std::string concerns;
            std::string blockingReason;
            std::string parseError;
        };

        std::string ExtractJsonField(std::string const& json, std::string const& key)
        {
            std::string const needle = "\"" + key + "\"";
            auto pos = json.find(needle);
            if (pos == std::string::npos) return {};
            pos = json.find(':', pos + needle.size());
            if (pos == std::string::npos) return {};
            ++pos;
            while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) ++pos;
            if (pos >= json.size() || json[pos] != '"') return {};
            ++pos;
            std::string val;
            while (pos < json.size())
            {
                char const c = json[pos++];
                if (c == '"') return val;
                if (c == '\\' && pos < json.size())
                {
                    char const e = json[pos++];
                    if (e == 'n') val.push_back('\n');
                    else if (e == 'r') val.push_back('\r');
                    else if (e == 't') val.push_back('\t');
                    else val.push_back(e);
                }
                else
                {
                    val.push_back(c);
                }
            }
            return {};
        }

        ParsedReview ParseReviewResponse(std::string const& rawText)
        {
            ParsedReview out;
            // Strip optional ```json fences around a JSON object
            std::string trimmed = rawText;
            auto const firstBrace = trimmed.find('{');
            auto const lastBrace = trimmed.rfind('}');
            if (firstBrace != std::string::npos && lastBrace != std::string::npos && lastBrace > firstBrace)
            {
                std::string const json = trimmed.substr(firstBrace, lastBrace - firstBrace + 1);
                auto const canon = canonical::Canonicalize(json);
                if (!canon.ok())
                {
                    out.parseError = "Peer review payload was not canonical JSON (" +
                        std::string(canonical::ErrorCodeText(canon.error)) + ").";
                    return out;
                }
                std::string disp = ExtractJsonField(canon.bytes, "disposition");
                std::transform(disp.begin(), disp.end(), disp.begin(),
                    [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
                out.concerns = ExtractJsonField(canon.bytes, "concerns");
                out.blockingReason = ExtractJsonField(canon.bytes, "blocking_reason");
                if (disp == "APPROVE" || disp == "APPROVED")
                {
                    out.valid = true;
                    out.approved = true;
                    return out;
                }
                if (disp == "BLOCK" || disp == "BLOCKED")
                {
                    if (out.blockingReason.empty())
                        out.blockingReason = !out.concerns.empty() ? out.concerns : "Reviewer raised a blocking objection.";
                    out.valid = true;
                    out.approved = false;
                    return out;
                }
            }
            out.parseError = "Peer review did not return a valid JSON review decision ({\"disposition\":\"APPROVE\"|\"BLOCK\",...}).";
            return out;
        }

        bool PathsEqualIgnoreCase(std::wstring_view a, std::wstring_view b)
        {
            if (a.size() != b.size()) return false;
            return _wcsnicmp(a.data(), b.data(), a.size()) == 0;
        }
    }

    ControlDirective ParseControlDirective(std::string_view text, bool hasAttachments)
    {
        if (hasAttachments) return ControlDirective::None;
        auto const isSpace = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
        std::size_t start = 0;
        while (start < text.size() && isSpace(static_cast<unsigned char>(text[start]))) ++start;
        std::size_t end = text.size();
        while (end > start && isSpace(static_cast<unsigned char>(text[end - 1]))) --end;
        if (start >= end) return ControlDirective::None;

        std::string lowered;
        lowered.reserve(end - start);
        for (std::size_t i = start; i < end; ++i)
        {
            lowered.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(text[i]))));
        }
        if (lowered == "/start") return ControlDirective::Start;
        if (lowered == "/pause") return ControlDirective::Pause;
        if (lowered == "/resume") return ControlDirective::Resume;
        if (lowered == "/stop") return ControlDirective::Stop;
        return ControlDirective::None;
    }

    bool IsControlOnlyContribution(std::string_view text, bool hasAttachments)
    {
        return ParseControlDirective(text, hasAttachments) != ControlDirective::None;
    }

    bool IsControlOnlyContribution(Contribution const& contribution)
    {
        return IsControlOnlyContribution(contribution.body, !contribution.attachments.empty());
    }

    TurnOrchestrator::TurnOrchestrator(Storage& storage, mcf::DispatcherPolicy dispatcherPolicy)
        : storage_(storage)
        , dispatcherPolicy_(std::move(dispatcherPolicy))
    {
    }

    TurnOrchestrator::~TurnOrchestrator()
    {
        std::vector<std::shared_ptr<kernel::Process>> procs;
        {
            std::lock_guard lock(mutex_);
            for (auto& item : activeProcesses_) procs.push_back(item.second);
            activeProcesses_.clear();
            startedProjects_.clear();
            pausedProjects_.clear();
        }
        for (auto& p : procs)
        {
            if (p) p->cancel();
        }
    }

    bool TurnOrchestrator::IsProjectStarted(std::string const& projectId) const
    {
        std::lock_guard lock(mutex_);
        return startedProjects_.find(projectId) != startedProjects_.end();
    }

    bool TurnOrchestrator::IsProjectPaused(std::string const& projectId) const
    {
        std::lock_guard lock(mutex_);
        return startedProjects_.find(projectId) != startedProjects_.end() &&
               pausedProjects_.find(projectId) != pausedProjects_.end();
    }

    std::size_t TurnOrchestrator::ReconcileOnLaunch()
    {
        {
            std::lock_guard lock(mutex_);
            startedProjects_.clear();
            pausedProjects_.clear();
        }
        return storage_.ReconcileSessionsOnLaunch();
    }

    void TurnOrchestrator::RevokeProjectPermission(std::string const& projectId, std::string const& reason)
    {
        {
            std::lock_guard lock(mutex_);
            startedProjects_.erase(projectId);
            pausedProjects_.erase(projectId);
        }
        try
        {
            auto sessions = storage_.LoadAgentSessions(projectId);
            for (auto& s : sessions)
            {
                if (s.state == "IDLE" || s.state == "PAUSED" || s.state == "STARTING" || s.state == "PAUSING")
                {
                    s.state = "STOPPED";
                    s.lastError = reason;
                    storage_.UpsertAgentSession(s);
                }
            }
        }
        catch (...) {}
    }

    void TurnOrchestrator::RegisterActiveProcess(std::string const& projectId, std::shared_ptr<kernel::Process> const& proc)
    {
        if (!proc) return;
        bool cancelNow = false;
        {
            std::lock_guard lock(mutex_);
            if (startedProjects_.find(projectId) == startedProjects_.end())
            {
                cancelNow = true;
            }
            else
            {
                activeProcesses_.emplace_back(projectId, proc);
            }
        }
        if (cancelNow) proc->cancel();
    }

    void TurnOrchestrator::UnregisterActiveProcess(std::string const& projectId, kernel::Process const* proc)
    {
        std::lock_guard lock(mutex_);
        activeProcesses_.erase(
            std::remove_if(activeProcesses_.begin(), activeProcesses_.end(),
                [&](auto const& item) { return item.first == projectId && item.second.get() == proc; }),
            activeProcesses_.end());
    }

    bool TurnOrchestrator::IsStopRequestedOrRevoked(std::string const& projectId) const
    {
        return !IsProjectStarted(projectId);
    }

    std::string TurnOrchestrator::ComputeTurnContextDigest(
        ProjectRecord const& project,
        Contribution const& contribution)
    {
        std::ostringstream raw;
        raw << "{\"approved_epoch\":\"" << project.approvedEpoch << "\""
            << ",\"context_version\":\"1\""
            << ",\"project_id\":" << JsonEscape(project.id)
            << ",\"project_root\":" << JsonEscape(project.canonicalPath)
            << ",\"submission_id\":" << JsonEscape(contribution.submissionId)
            << ",\"user_text\":" << JsonEscape(contribution.body)
            << "}";
        auto const canon = canonical::Canonicalize(raw.str());
        if (!canon.ok()) return Sha256Utf8(raw.str());
        return Sha256Utf8(canon.bytes);
    }

    StartOutcome TurnOrchestrator::ExplicitStart(
        std::string const& projectId,
        std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections)
    {
        StartOutcome out;
        auto const project = storage_.Project(projectId);
        if (!project)
        {
            out.failureReasonEn = "Cannot start sessions: bound project identity was not found.";
            return out;
        }
        if (project->closed)
        {
            out.failureReasonEn = "Cannot start sessions on a closed project. Use Reopen Project first.";
            return out;
        }

        std::wstring const projectRootW = Utf8ToWide(project->canonicalPath);
        auto const savedPins = storage_.LoadCliPins();
        // Read once: a repeated Start keeps what was already observed, and the
        // per-CLI loop below must not see a half-updated table.
        auto const existing = storage_.LoadAgentSessions(projectId);
        bool const alreadyStarted = IsProjectStarted(projectId);
        std::vector<AgentSessionRecord> candidateSessions;
        std::vector<std::string> blockers;

        // C08 #2: UNKNOWN is an unresolved physical outcome, and its transition
        // rule is "no restart/reuse until reconciliation or Handoff #9". A Start
        // that re-admitted the CLI would overwrite the only durable record of
        // that uncertainty with a fresh STARTING row while the prior process
        // tree may still be effect-capable. So the unresolved rows are preserved
        // and Start is refused.
        //
        // What proof resolves them: an owning reconciliation that observes the
        // prior process tree and its attributable helpers/services ceased or
        // were effectively revoked, then records a settled state (STOPPED,
        // FAILED or RETIRED); or a completed Handoff #9 replacing the session.
        // This slice stores no process identity with the session, so it cannot
        // establish cessation itself and must not guess one. PAUSING/STOPPING
        // are unresolved for the same reason, and IDLE/BUSY/PAUSED with no
        // in-memory Start permission is an inconsistent durable state that also
        // fails closed.
        for (auto const& prev : existing)
        {
            bool const inconsistentWithoutPermission =
                !alreadyStarted &&
                (prev.state == kSessionStateIdle || prev.state == kSessionStateBusy ||
                 prev.state == kSessionStatePaused);
            if (gateway::IsSessionOutcomeUnresolved(prev.state) || inconsistentWithoutPermission)
            {
                std::string const cliName = DisplayNameUtf8(CliFromKey(prev.cliKey));
                blockers.push_back(cliName + " session " + prev.sessionId + " is recorded " + prev.state +
                    ": its prior outcome is unresolved. Reconcile the recorded session outcome, or complete a "
                    "Handoff #9 replacement, before Start; a restart is not a reconciliation.");
            }
        }
        if (!blockers.empty())
        {
            // An unresolved record revokes this run's permission as well: a
            // session whose outcome is unknown must not be reused by a turn.
            {
                std::lock_guard lock(mutex_);
                startedProjects_.erase(projectId);
                pausedProjects_.erase(projectId);
            }
            out.ok = false;
            out.failureReasonEn = blockers.front();
            for (std::size_t idx = 1; idx < blockers.size(); ++idx)
                out.failureReasonEn += " | " + blockers[idx];
            out.summaryEn = "Start refused: " + out.failureReasonEn;
            // Preserve the durable rows exactly; a refused Start writes nothing.
            out.sessions = existing;
            return out;
        }

        for (int i = 0; i < gateway::kCliCount; ++i)
        {
            auto const cli = static_cast<gateway::Cli>(i);
            std::string const cliKey = gateway::CliKey(cli);
            std::string const cliName = DisplayNameUtf8(cli);
            auto const& det = detections[static_cast<std::size_t>(i)];

            AgentSessionRecord sess;
            sess.sessionId = NewUuid();
            sess.projectId = projectId;
            sess.cliKey = cliKey;
            sess.approvedEpoch = project->approvedEpoch;
            sess.workspaceRoot = project->canonicalPath;
            sess.stopHold = false;

            if (!det)
            {
                sess.state = "FAILED";
                sess.lastError = cliName + " detection has not completed yet.";
                blockers.push_back(sess.lastError);
                storage_.UpsertAgentSession(sess);
                candidateSessions.push_back(std::move(sess));
                continue;
            }
            if (det->requiresSelection || !det->pinned)
            {
                sess.state = "FAILED";
                sess.lastError = cliName + " requires explicit executable selection before Start.";
                blockers.push_back(sess.lastError);
                storage_.UpsertAgentSession(sess);
                candidateSessions.push_back(std::move(sess));
                continue;
            }
            if (det->readiness != gateway::Readiness::Ready)
            {
                sess.state = "FAILED";
                sess.pinnedPath = WideToUtf8(det->pinned->canonicalPath);
                sess.pinnedSha256 = det->pinned->sha256;
                sess.lastError = cliName + " is " + WideToUtf8(gateway::ReadinessText(det->readiness)) +
                    ": " + WideToUtf8(det->reason);
                blockers.push_back(sess.lastError);
                storage_.UpsertAgentSession(sess);
                candidateSessions.push_back(std::move(sess));
                continue;
            }

            // If a durable pin exists in cli_pins, it must match the candidate being started.
            bool pinMismatch = false;
            std::string pinMismatchReason;
            for (auto const& sp : savedPins)
            {
                if (sp.cliKey == cliKey && !sp.canonicalPath.empty())
                {
                    if (!PathsEqualIgnoreCase(Utf8ToWide(sp.canonicalPath), det->pinned->canonicalPath) ||
                        (!sp.sha256.empty() && sp.sha256 != det->pinned->sha256))
                    {
                        pinMismatch = true;
                        pinMismatchReason = cliName + " executable differs from the saved CLI pin; re-confirm or re-select before Start.";
                    }
                    break;
                }
            }
            if (pinMismatch)
            {
                sess.state = "FAILED";
                sess.pinnedPath = WideToUtf8(det->pinned->canonicalPath);
                sess.pinnedSha256 = det->pinned->sha256;
                sess.lastError = pinMismatchReason;
                blockers.push_back(sess.lastError);
                storage_.UpsertAgentSession(sess);
                candidateSessions.push_back(std::move(sess));
                continue;
            }

            auto const admission = adapters::VerifySessionAdmissionAndConfinement(
                cli, det->pinned->canonicalPath, det->pinned->sha256, projectRootW, projectRootW,
                adapters::OperationProfile::ChatReadOnly);
            sess.pinnedPath = WideToUtf8(det->pinned->canonicalPath);
            sess.pinnedSha256 = det->pinned->sha256;
            if (!admission.admitted)
            {
                sess.state = "FAILED";
                sess.lastError = cliName + " session admission refused: " + admission.reasonEn;
                blockers.push_back(sess.lastError);
                storage_.UpsertAgentSession(sess);
                candidateSessions.push_back(std::move(sess));
                continue;
            }

            // Preserve any prior CLI session reference when re-admitting same pinned binary & epoch
            std::string priorState;
            for (auto const& prev : existing)
            {
                if (prev.cliKey == cliKey && prev.pinnedSha256 == sess.pinnedSha256 &&
                    prev.approvedEpoch == sess.approvedEpoch)
                {
                    if (!prev.cliSessionRef.empty()) sess.cliSessionRef = prev.cliSessionRef;
                    priorState = prev.state;
                }
            }

            // C08 agent-session truth: admission is not a launch. A fresh
            // admission records STARTING (StartAgentSession committed the launch
            // intent; RecordSessionStarted has not observed a process or native
            // handshake), never IDLE. A repeated Start on a project that already
            // holds permission in this run keeps an already observed state rather
            // than downgrading it; a FAILED row is retried as a new STARTING.
            bool const priorObserved =
                priorState == kSessionStateIdle || priorState == kSessionStateBusy ||
                IsSessionAdmittedNotLaunched(priorState);
            if (alreadyStarted && priorObserved)
            {
                sess.state = priorState;
                sess.lastError = IsSessionAdmittedNotLaunched(priorState)
                    ? kAdmittedNotLaunchedReason
                    : std::string{};
            }
            else if (alreadyStarted && priorState == kSessionStatePaused)
            {
                // Start clears the pause hold, so a paused session returns to
                // IDLE rather than staying PAUSED with no pause flag set.
                sess.state = kSessionStateIdle;
                sess.lastError.clear();
            }
            else
            {
                sess.state = kSessionStateStarting;
                sess.lastError = kAdmittedNotLaunchedReason;
            }
            storage_.UpsertAgentSession(sess);
            candidateSessions.push_back(std::move(sess));
        }

        out.sessions = std::move(candidateSessions);
        if (!blockers.empty())
        {
            {
                std::lock_guard lock(mutex_);
                startedProjects_.erase(projectId);
                pausedProjects_.erase(projectId);
            }
            out.ok = false;
            out.failureReasonEn = blockers.front();
            for (std::size_t idx = 1; idx < blockers.size(); ++idx)
                out.failureReasonEn += " | " + blockers[idx];
            out.summaryEn = "Start incomplete: " + out.failureReasonEn;
            return out;
        }

        {
            std::lock_guard lock(mutex_);
            startedProjects_.insert(projectId);
            pausedProjects_.erase(projectId);
        }
        if (auto const freshProj = storage_.Project(projectId);
            freshProj && !freshProj->closed &&
            (freshProj->lifecyclePhase == ProjectLifecyclePhase::OPEN_IDLE ||
             freshProj->lifecyclePhase == ProjectLifecyclePhase::PAUSED))
        {
            std::string lifecycleErr;
            (void)storage_.TransitionProjectLifecycle(
                projectId, freshProj->version, ProjectLifecyclePhase::OPEN_ACTIVE,
                "Explicit Start admitted all three project-scoped CLI sessions.", &lifecycleErr);
        }
        std::size_t admittedNotLaunched = 0;
        std::size_t observedSessions = 0;
        for (auto const& s : out.sessions)
        {
            if (IsSessionAdmittedNotLaunched(s.state)) ++admittedNotLaunched;
            else if (s.state == kSessionStateIdle || s.state == kSessionStateBusy || s.state == kSessionStatePaused)
                ++observedSessions;
        }
        out.ok = true;
        out.summaryEn = "Start admitted: all three project-scoped CLI sessions "
                        "(Hermes Agent CLI, Kilo Code CLI, Claude Code CLI) passed admission.";
        if (admittedNotLaunched > 0)
            out.summaryEn += " " + std::to_string(admittedNotLaunched) +
                " session(s) are recorded STARTING: no CLI process launch or native handshake has been observed yet.";
        if (observedSessions > 0)
            out.summaryEn += " " + std::to_string(observedSessions) +
                " session(s) keep an already observed state from earlier work in this run.";
        return out;
    }

    PauseOutcome TurnOrchestrator::ExplicitPause(std::string const& projectId)
    {
        PauseOutcome out;
        if (projectId.empty())
        {
            out.summaryEn = "Cannot pause: no project is bound.";
            return out;
        }
        auto const project = storage_.Project(projectId);
        if (!project)
        {
            out.summaryEn = "Cannot pause: bound project identity was not found.";
            return out;
        }
        if (project->closed)
        {
            out.summaryEn = "Cannot pause: project is closed.";
            return out;
        }
        {
            std::lock_guard lock(mutex_);
            if (startedProjects_.find(projectId) == startedProjects_.end())
            {
                out.summaryEn = "Cannot pause: project sessions are not started. Press Start first or Stop to hold.";
                return out;
            }
            pausedProjects_.insert(projectId);
        }

        auto sessions = storage_.LoadAgentSessions(projectId);
        bool anyBusy = false;
        std::size_t pausedCount = 0;
        std::size_t unlaunchedCount = 0;
        for (auto& s : sessions)
        {
            if (s.state == kSessionStateIdle)
            {
                s.state = kSessionStatePaused;
                s.lastError = "Paused by user; further turn dispatches held until Resume or Start.";
                storage_.UpsertAgentSession(s);
                ++pausedCount;
            }
            else if (s.state == kSessionStateBusy)
            {
                anyBusy = true;
            }
            else if (IsSessionAdmittedNotLaunched(s.state))
            {
                // No launch was observed, so there is no running session to
                // pause. It stays STARTING and is not reported as PAUSED.
                ++unlaunchedCount;
            }
        }
        out.sessions = std::move(sessions);
        out.ok = true;
        if (auto const freshProj = storage_.Project(projectId);
            freshProj && !freshProj->closed &&
            (freshProj->lifecyclePhase == ProjectLifecyclePhase::OPEN_ACTIVE ||
             freshProj->lifecyclePhase == ProjectLifecyclePhase::OPEN_IDLE))
        {
            std::string lifecycleErr;
            (void)storage_.TransitionProjectLifecycle(
                projectId, freshProj->version, ProjectLifecyclePhase::PAUSED,
                "Explicit Pause held project-scoped CLI sessions.", &lifecycleErr);
        }
        if (anyBusy)
        {
            out.summaryEn = "Paused: further turn dispatches held; active CLI call will pause before next stage (use Stop to cancel immediately).";
        }
        else if (unlaunchedCount > 0)
        {
            out.summaryEn = "Paused: further turn dispatches held; " + std::to_string(unlaunchedCount) +
                " admitted session(s) have no observed launch and remain STARTING (not reported as PAUSED).";
            if (pausedCount > 0)
                out.summaryEn += " " + std::to_string(pausedCount) + " IDLE session(s) transitioned to PAUSED.";
        }
        else
        {
            out.summaryEn = "Paused: all IDLE project-scoped CLI sessions transitioned to PAUSED; further turn dispatches held.";
        }
        return out;
    }

    ResumeOutcome TurnOrchestrator::ExplicitResume(
        std::string const& projectId,
        std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections)
    {
        ResumeOutcome out;
        if (!IsProjectStarted(projectId))
        {
            out.failureReasonEn = "Cannot resume: project sessions are not started. Press Start first.";
            out.summaryEn = out.failureReasonEn;
            return out;
        }
        auto const reval = RevalidateProjectSessions(projectId, detections);
        if (!reval.valid)
        {
            out.failureReasonEn = reval.reasonEn;
            out.summaryEn = "Resume refused: " + reval.reasonEn;
            out.sessions = reval.sessions;
            return out;
        }
        {
            std::lock_guard lock(mutex_);
            pausedProjects_.erase(projectId);
        }
        auto sessions = storage_.LoadAgentSessions(projectId);
        std::size_t resumedCount = 0;
        std::size_t unlaunchedCount = 0;
        for (auto& s : sessions)
        {
            if (s.state == kSessionStatePaused)
            {
                s.state = kSessionStateIdle;
                s.lastError.clear();
                storage_.UpsertAgentSession(s);
                ++resumedCount;
            }
            else if (IsSessionAdmittedNotLaunched(s.state))
            {
                ++unlaunchedCount;
            }
        }
        out.sessions = std::move(sessions);
        out.ok = true;
        if (auto const freshProj = storage_.Project(projectId);
            freshProj && !freshProj->closed &&
            freshProj->lifecyclePhase == ProjectLifecyclePhase::PAUSED)
        {
            std::string lifecycleErr;
            (void)storage_.TransitionProjectLifecycle(
                projectId, freshProj->version, ProjectLifecyclePhase::OPEN_ACTIVE,
                "Explicit Resume returned project-scoped CLI sessions to active.", &lifecycleErr);
        }
        out.summaryEn = "Resumed: further turn dispatches permitted; " + std::to_string(resumedCount) +
            " paused session(s) returned to IDLE.";
        if (unlaunchedCount > 0)
            out.summaryEn += " " + std::to_string(unlaunchedCount) +
                " admitted session(s) still await their first observed CLI launch.";
        return out;
    }

    RevalidationOutcome TurnOrchestrator::RevalidateProjectSessions(
        std::string const& projectId,
        std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections)
    {
        RevalidationOutcome out;
        if (projectId.empty() || !IsProjectStarted(projectId))
        {
            out.reasonEn = "Project does not hold Start permission in this application run.";
            return out;
        }

        auto const project = storage_.Project(projectId);
        if (!project)
        {
            out.reasonEn = "Bound project record is no longer present; Start permission revoked.";
            RevokeProjectPermission(projectId, out.reasonEn);
            return out;
        }
        if (project->closed)
        {
            out.reasonEn = "Project is closed; Start permission revoked. Reopen Project and press Start.";
            RevokeProjectPermission(projectId, out.reasonEn);
            return out;
        }

        auto const sessions = storage_.LoadAgentSessions(projectId);
        if (sessions.size() != static_cast<std::size_t>(gateway::kCliCount))
        {
            out.reasonEn = "Project does not have all three admitted CLI sessions; fresh Start required.";
            RevokeProjectPermission(projectId, out.reasonEn);
            return out;
        }

        bool const pausedNow = IsProjectPaused(projectId);
        auto const savedPins = storage_.LoadCliPins();
        std::wstring const projectRootW = Utf8ToWide(project->canonicalPath);
        bool anyAdmittedNotLaunched = false;

        for (int i = 0; i < gateway::kCliCount; ++i)
        {
            auto const cli = static_cast<gateway::Cli>(i);
            std::string const cliKey = gateway::CliKey(cli);
            std::string const cliName = DisplayNameUtf8(cli);

            AgentSessionRecord const* sess = nullptr;
            for (auto const& s : sessions)
            {
                if (s.cliKey == cliKey) { sess = &s; break; }
            }
            if (!sess)
            {
                out.reasonEn = cliName + " session record is missing; Start permission revoked.";
                RevokeProjectPermission(projectId, out.reasonEn);
                return out;
            }
            if (sess->stopHold)
            {
                out.reasonEn = "Durable stop hold is active for project sessions; fresh Start required.";
                RevokeProjectPermission(projectId, out.reasonEn);
                return out;
            }
            if (sess->approvedEpoch != project->approvedEpoch)
            {
                out.reasonEn = "Project epoch changed since session Start; Start permission revoked.";
                RevokeProjectPermission(projectId, out.reasonEn);
                return out;
            }
            if (!PathsEqualIgnoreCase(Utf8ToWide(sess->workspaceRoot), projectRootW))
            {
                out.reasonEn = cliName + " session workspace root does not match bound project root; Start permission revoked.";
                RevokeProjectPermission(projectId, out.reasonEn);
                return out;
            }

            if (IsSessionAdmittedNotLaunched(sess->state)) anyAdmittedNotLaunched = true;
            if (pausedNow)
            {
                if (sess->state != kSessionStatePaused && sess->state != kSessionStateIdle &&
                    sess->state != kSessionStateBusy && !IsSessionAdmittedNotLaunched(sess->state))
                {
                    out.reasonEn = cliName + " session is " + sess->state + "; Start permission revoked.";
                    RevokeProjectPermission(projectId, out.reasonEn);
                    return out;
                }
            }
            else
            {
                if (sess->state != kSessionStateIdle && sess->state != kSessionStateBusy &&
                    !IsSessionAdmittedNotLaunched(sess->state))
                {
                    out.reasonEn = cliName + " session is " + sess->state + "; Start permission revoked.";
                    RevokeProjectPermission(projectId, out.reasonEn);
                    return out;
                }
            }

            auto const& det = detections[static_cast<std::size_t>(i)];
            if (!det || det->requiresSelection || !det->pinned || det->readiness != gateway::Readiness::Ready)
            {
                out.reasonEn = cliName + " readiness or pin is unconfirmed; Start permission revoked pending reconfirmation.";
                RevokeProjectPermission(projectId, out.reasonEn);
                return out;
            }
            if (sess->pinnedSha256.empty() || sess->pinnedSha256 != det->pinned->sha256 ||
                !PathsEqualIgnoreCase(Utf8ToWide(sess->pinnedPath), det->pinned->canonicalPath))
            {
                out.reasonEn = cliName + " executable pin or SHA-256 changed since Start; Start permission revoked.";
                RevokeProjectPermission(projectId, out.reasonEn);
                return out;
            }
            for (auto const& sp : savedPins)
            {
                if (sp.cliKey == cliKey && !sp.canonicalPath.empty())
                {
                    if (!PathsEqualIgnoreCase(Utf8ToWide(sp.canonicalPath), det->pinned->canonicalPath) ||
                        (!sp.sha256.empty() && sp.sha256 != det->pinned->sha256))
                    {
                        out.reasonEn = cliName + " durable pin record changed since Start; Start permission revoked.";
                        RevokeProjectPermission(projectId, out.reasonEn);
                        return out;
                    }
                    break;
                }
            }

            auto const admission = adapters::VerifySessionAdmissionAndConfinement(
                cli, det->pinned->canonicalPath, sess->pinnedSha256, projectRootW, projectRootW,
                adapters::OperationProfile::ChatReadOnly);
            if (!admission.admitted)
            {
                out.reasonEn = cliName + " revalidation refused: " + admission.reasonEn;
                RevokeProjectPermission(projectId, out.reasonEn);
                return out;
            }
        }

        out.valid = true;
        out.paused = pausedNow;
        out.sessions = sessions;
        if (pausedNow)
            out.reasonEn = "Project sessions revalidated; paused sessions hold further dispatches.";
        else if (anyAdmittedNotLaunched)
            out.reasonEn = "Project sessions revalidated; admitted sessions with no observed CLI launch remain STARTING (not reported as IDLE).";
        else
            out.reasonEn = "Project sessions revalidated and healthy (IDLE).";
        return out;
    }

    SwitchObservation TurnOrchestrator::EvaluateSwitchObservation(
        std::string const& activeProjectId,
        bool turnRunInFlight) const
    {
        if (activeProjectId.empty())
        {
            return SwitchObservation::NoAdmittedSessions;
        }
        if (turnRunInFlight)
        {
            return SwitchObservation::Unknown;
        }

        bool started = false;
        {
            std::lock_guard lock(mutex_);
            for (auto const& item : activeProcesses_)
            {
                if (item.first == activeProjectId && item.second && item.second->activeProcessCount() > 0)
                {
                    return SwitchObservation::Unknown;
                }
            }
            started = (startedProjects_.find(activeProjectId) != startedProjects_.end());
        }

        std::vector<AgentSessionRecord> sessions;
        std::optional<ProjectRecord> project;
        try
        {
            project = storage_.Project(activeProjectId);
            sessions = storage_.LoadAgentSessions(activeProjectId);
        }
        catch (...)
        {
            return SwitchObservation::Unknown;
        }

        for (auto const& s : sessions)
        {
            if (s.state == "STARTING" || s.state == "BUSY" || s.state == "PAUSING" ||
                s.state == "STOPPING" || s.state == "UNKNOWN")
            {
                return SwitchObservation::Unknown;
            }
        }

        if (!started)
        {
            for (auto const& s : sessions)
            {
                if (s.state == "IDLE" || s.state == "PAUSED")
                {
                    // Inconsistent durable session without in-memory Start permission: fail closed.
                    return SwitchObservation::Unknown;
                }
            }
            return SwitchObservation::NoAdmittedSessions;
        }

        if (!project || sessions.size() != static_cast<std::size_t>(gateway::kCliCount))
        {
            return SwitchObservation::Unknown;
        }

        std::wstring const projectRootW = Utf8ToWide(project->canonicalPath);
        auto const currentEpoch = project->approvedEpoch;
        for (auto const& s : sessions)
        {
            if ((s.state != "IDLE" && s.state != "PAUSED") || s.stopHold)
            {
                return SwitchObservation::Unknown;
            }
            if (!PathsEqualIgnoreCase(Utf8ToWide(s.workspaceRoot), projectRootW))
            {
                return SwitchObservation::Unknown;
            }
            if (s.approvedEpoch != currentEpoch)
            {
                // A session admitted under a superseded project epoch cannot
                // prove that the old activity is isolated from the current one.
                return SwitchObservation::Unknown;
            }
        }
        return SwitchObservation::IsolatedAndSupervised;
    }

    StopOutcome TurnOrchestrator::ExplicitStop(std::string const& projectId)
    {
        StopOutcome out;
        std::vector<std::shared_ptr<kernel::Process>> toCancel;
        {
            std::lock_guard lock(mutex_);
            startedProjects_.erase(projectId);
            pausedProjects_.erase(projectId);
            for (auto const& item : activeProcesses_)
            {
                if (item.first == projectId && item.second) toCancel.push_back(item.second);
            }
        }
        for (auto& p : toCancel)
        {
            p->cancel();
        }
        out.cancelledTrees = toCancel.size();

        if (!projectId.empty())
        {
            storage_.SetProjectStopHold(projectId, true, "STOPPED",
                "Explicit Stop halted active sessions until a later Start.");
            auto const turns = storage_.LoadChatTurns(projectId);
            for (auto const& t : turns)
            {
                if (t.state == "COLLECTING_RESPONSES" || t.state == "DRAFTING" ||
                    t.state == "REVIEWING" || t.state == "REVISING" || t.state == "PAUSED")
                {
                    storage_.UpdateChatTurnState(t.turnId, "STOPPED",
                        "Stopped by explicit user Stop before turn finalization.");
                }
            }
            if (auto const freshProj = storage_.Project(projectId);
                freshProj && !freshProj->closed &&
                (freshProj->lifecyclePhase == ProjectLifecyclePhase::OPEN_ACTIVE ||
                 freshProj->lifecyclePhase == ProjectLifecyclePhase::PAUSED))
            {
                std::string lifecycleErr;
                (void)storage_.TransitionProjectLifecycle(
                    projectId, freshProj->version, ProjectLifecyclePhase::OPEN_IDLE,
                    "Explicit Stop halted active sessions and returned project to idle.", &lifecycleErr);
            }
        }
        out.ok = true;
        out.summaryEn = toCancel.empty()
            ? "Stop recorded. Active project sessions held until next Start."
            : ("Stop cancelled " + std::to_string(toCancel.size()) + " active CLI process tree(s) and held project sessions until next Start.");
        return out;
    }

    std::optional<ChatTurnRecord> TurnOrchestrator::TryAllocateTurnForContribution(
        std::string const& projectId,
        Contribution const& contribution)
    {
        if (IsControlOnlyContribution(contribution))
        {
            return std::nullopt;
        }
        return EnsureTurnAllocated(projectId, contribution);
    }

    ChatTurnRecord TurnOrchestrator::EnsureTurnAllocated(
        std::string const& projectId,
        Contribution const& contribution)
    {
        if (IsControlOnlyContribution(contribution))
        {
            throw std::logic_error("Control-only contributions do not allocate Chat turns or writer ordinals.");
        }
        auto const project = storage_.Project(projectId);
        if (!project) throw std::runtime_error("Bound project not found");
        std::string const digest = ComputeTurnContextDigest(*project, contribution);
        std::string const contribId = contribution.submissionId;
        return storage_.AllocateChatTurn(
            projectId, contribId, contribution.submissionId,
            project->approvedEpoch, digest);
    }

    TurnOutcome TurnOrchestrator::ExecuteTurn(
        std::string const& projectId,
        Contribution const& contribution,
        std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections,
        std::chrono::milliseconds perInvocationBudget)
    {
        TurnOutcome out;
        if (IsControlOnlyContribution(contribution))
        {
            out.isControlOnly = true;
            out.statusEn = "Control-only contribution recorded; no Chat turn or writer ordinal allocated.";
            return out;
        }

        auto const project = storage_.Project(projectId);
        if (!project)
        {
            out.blockedReasonEn = "Bound project record was not found.";
            return out;
        }
        if (project->closed)
        {
            out.blockedReasonEn = "Project is closed; explicit Reopen Project required.";
            return out;
        }

        ChatTurnRecord turn = EnsureTurnAllocated(projectId, contribution);
        out.turn = turn;

        // Check if already finalized (idempotent)
        for (auto const& r : storage_.LoadConsolidatedReplies(projectId))
        {
            if (r.turnId == turn.turnId)
            {
                out.completed = true;
                out.reply = r;
                out.statusEn = "Turn already finalized.";
                return out;
            }
        }

        if (!IsProjectStarted(projectId))
        {
            out.waitingForStart = true;
            out.statusEn = "Contribution persisted; waiting for explicit Start to run three-agent turn.";
            return out;
        }

        if (IsProjectPaused(projectId))
        {
            out.paused = true;
            out.statusEn = "Project sessions are paused; turn dispatch is held until Resume or Start.";
            return out;
        }

        auto const reval = RevalidateProjectSessions(projectId, detections);
        if (!reval.valid)
        {
            out.waitingForStart = true;
            out.blockedReasonEn = reval.reasonEn;
            out.statusEn = reval.reasonEn;
            return out;
        }
        auto sessions = reval.sessions;

        auto sessionForKey = [&](std::string const& key) -> AgentSessionRecord
        {
            for (auto const& s : sessions) if (s.cliKey == key) return s;
            return AgentSessionRecord{};
        };

        auto detectionForCli = [&](gateway::Cli cli) -> std::optional<gateway::Detection>
        {
            return detections[static_cast<std::size_t>(cli)];
        };

        auto const allowedTokens = AllowedTechnicalTokens(*project, contribution);
        std::wstring const projectRootW = Utf8ToWide(project->canonicalPath);

        // Helper to run one headless CLI prompt under Start/Pause/Stop/confinement gates
        auto invokeOneCli = [&](std::string const& cliKey, std::string const& promptText,
                                std::string const& payloadType, std::string const& stageLabel,
                                std::string& outError, std::string& outBody) -> bool
        {
            if (IsStopRequestedOrRevoked(projectId))
            {
                out.stopped = true;
                outError = "Cancelled by explicit Stop.";
                return false;
            }
            if (IsProjectPaused(projectId))
            {
                for (auto& s : sessions)
                {
                    if (s.state == "IDLE")
                    {
                        s.state = "PAUSED";
                        s.lastError = "Paused by user; further turn dispatches held until Resume or Start.";
                        storage_.UpsertAgentSession(s);
                    }
                }
                out.paused = true;
                outError = "Paused by user; turn dispatch held until Resume or Start.";
                return false;
            }
            gateway::Cli const cli = CliFromKey(cliKey);
            auto const det = detectionForCli(cli);
            AgentSessionRecord sess = sessionForKey(cliKey);
            if (!det || !det->pinned || det->readiness != gateway::Readiness::Ready)
            {
                outError = DisplayNameUtf8(cli) + " is not READY or pinned.";
                return false;
            }
            if (sess.pinnedSha256 != det->pinned->sha256)
            {
                outError = DisplayNameUtf8(cli) + " executable changed since session Start; re-Start required.";
                return false;
            }

            // MCF identifies the project by its canonical domain UUID, never by
            // the storage key: legacy project keys remain immutable and are not
            // necessarily UUIDs, while the envelope contract requires one.
            if (!canonical::IsCanonicalUuid(project->domainId))
            {
                outError = "The project has no canonical domain identity; MCF delivery cannot be identified.";
                return false;
            }

            // C08: AssignSessionOperation moves IDLE -> BUSY. A session still in
            // STARTING (admitted, launch never observed) stays STARTING through
            // its first launch; the observed native reply below is what records
            // IDLE. This is deliberate and is not a missing transition: C08's
            // session machine has no STARTING -> BUSY edge, because BUSY means an
            // operation was assigned to an already observed session. A first
            // launch is the observation itself, so it is recorded only when the
            // reply (process identity + native handshake) is admitted. Never
            // claim a running session before the launch.
            bool const firstLaunch = IsSessionAdmittedNotLaunched(sess.state);
            if (firstLaunch)
            {
                sess.lastError = "Launching the CLI for this operation; awaiting the observed native handshake.";
            }
            else
            {
                sess.state = kSessionStateBusy;
                sess.lastError.clear();
            }
            storage_.UpsertAgentSession(sess);

            std::string promptPayload = "{\"prompt\":" + JsonEscape(promptText) + "}";
            if (auto const canon = canonical::Canonicalize(promptPayload); canon.ok()) promptPayload = canon.bytes;

            // Every prompt goes through MCF-v2: it is persisted and its attempt
            // recorded before the adapter runs, and its reply is admitted before
            // it is returned. The adapter remains the transport.
            mcf::DispatchRequest dispatch;
            dispatch.projectId = project->domainId;
            dispatch.approvedEpoch = std::to_string(project->approvedEpoch);
            dispatch.sessionId = sess.sessionId;
            dispatch.contributionId = contribution.submissionId;
            dispatch.contextDigest = turn.contextDigest;
            dispatch.operationKey = turn.turnId + ":" + cliKey + ":" + stageLabel;
            dispatch.orderingScope = "turn:" + turn.turnId + ":" + cliKey + ":" + stageLabel;
            dispatch.recipient = cliKey;
            dispatch.payloadType = payloadType;
            dispatch.payload = promptPayload;

            mcf::McfDispatcher dispatcher(storage_, dispatcherPolicy_);
            mcf::DispatchOutcome const dispatchOutcome = dispatcher.Deliver(dispatch,
                [&](McfOutboxRecord const& outbound) -> mcf::DeliveryAttempt
                {
                    (void)outbound; // durable identity; the adapter is the transport
                    mcf::DeliveryAttempt attempt;
                    adapters::InvocationRequest req;
                    req.cli = cli;
                    req.operationProfile = adapters::OperationProfile::ChatReadOnly;
                    req.executablePath = det->pinned->canonicalPath;
                    req.expectedSha256 = det->pinned->sha256;
                    req.projectRoot = projectRootW;
                    req.executionDirectory = projectRootW;
                    req.projectId = projectId;
                    req.sessionRef = sess.cliSessionRef;
                    req.prompt = promptText;
                    req.wallClock = perInvocationBudget;
                    req.onProcessLaunched = [&](std::shared_ptr<kernel::Process> const& p)
                    {
                        RegisterActiveProcess(projectId, p);
                    };

                    adapters::InvocationOutcome res = adapters::InvokeHeadlessTurn(req);
                    // Clear tracked pointer (best effort: Wait already finished, so clear all non-active for project)
                    {
                        std::lock_guard lock(mutex_);
                        activeProcesses_.erase(
                            std::remove_if(activeProcesses_.begin(), activeProcesses_.end(),
                                [&](auto const& item) {
                                    return item.first == projectId && (!item.second || item.second->activeProcessCount() == 0);
                                }),
                            activeProcesses_.end());
                    }

                    attempt.observedSessionRef = res.observedSessionRef;
                    if (res.cancelled || IsStopRequestedOrRevoked(projectId))
                    {
                        attempt.cancelled = true;
                        attempt.errorMessage = "Cancelled by explicit Stop.";
                        return attempt;
                    }
                    if (!res.ok)
                    {
                        attempt.timedOut = res.timedOut;
                        attempt.errorMessage = res.errorMessage;
                        return attempt;
                    }
                    attempt.ok = true;
                    attempt.responseText = res.responseText;
                    return attempt;
                });

            if (dispatchOutcome.cancelled || IsStopRequestedOrRevoked(projectId))
            {
                out.stopped = true;
                sess.state = kSessionStateStopped;
                sess.stopHold = true;
                sess.lastError = "Cancelled by explicit Stop.";
                storage_.UpsertAgentSession(sess);
                outError = sess.lastError;
                return false;
            }

            if (!dispatchOutcome.observedSessionRef.empty()) sess.cliSessionRef = dispatchOutcome.observedSessionRef;
            if (!dispatchOutcome.delivered)
            {
                sess.state = kSessionStateFailed;
                sess.lastError = dispatchOutcome.errorEn;
                storage_.UpsertAgentSession(sess);
                outError = DisplayNameUtf8(cli) + " failed: " + dispatchOutcome.errorEn;
                return false;
            }

            if (IsProjectPaused(projectId))
            {
                sess.state = kSessionStatePaused;
                sess.lastError = "Paused by user; further turn dispatches held until Resume or Start.";
            }
            else
            {
                // The CLI's native reply was parsed and admitted, so the launch
                // and handshake this session was waiting for are now observed.
                sess.state = kSessionStateIdle;
                sess.lastError = dispatchOutcome.observedSessionRef.empty()
                    ? "Started; the CLI's native reply was observed but it reported no session identifier."
                    : std::string{};
            }
            storage_.UpsertAgentSession(sess);
            // Refresh local copy
            for (auto& s : sessions) if (s.cliKey == cliKey) s = sess;
            outBody = dispatchOutcome.responseText;
            return true;
        };

        // ------------------------------------------------------------------
        // Step 1: Three Isolated Independent Responses
        // ------------------------------------------------------------------
        storage_.UpdateChatTurnState(turn.turnId, "COLLECTING_RESPONSES", "");

        auto existingResponses = storage_.LoadAgentChatResponses(turn.turnId);
        auto hasAcceptedResponse = [&](std::string const& cliKey) -> bool
        {
            for (auto const& r : existingResponses)
            {
                if (r.cliKey == cliKey && r.status == "ACCEPTED" && r.contextDigest == turn.contextDigest)
                    return true;
            }
            return false;
        };

        std::string const isolatedPrompt =
            "You are answering independently inside Mayasaba for project \"" + project->displayName + "\".\n"
            "Write strictly in English. Be concise and helpful. Do not claim to have edited files or run external commands.\n\n"
            "User message:\n" + contribution.body;

        for (char const* cliKey : { "hermes", "kilo-code", "claude-code" })
        {
            if (hasAcceptedResponse(cliKey)) continue;

            std::string err, body;
            bool const ok = invokeOneCli(cliKey, isolatedPrompt, "IsolatedChatPrompt", "response", err, body);
            if (out.stopped)
            {
                storage_.UpdateChatTurnState(turn.turnId, "STOPPED", err);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                out.blockedReasonEn = err;
                return out;
            }
            if (out.paused)
            {
                storage_.UpdateChatTurnState(turn.turnId, "PAUSED", err);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                out.statusEn = err;
                return out;
            }

            AgentChatResponseRecord rec;
            rec.responseId = NewUuid();
            rec.turnId = turn.turnId;
            rec.projectId = projectId;
            rec.cliKey = cliKey;
            rec.sessionId = sessionForKey(cliKey).sessionId;
            rec.contextDigest = turn.contextDigest;

            if (!ok)
            {
                rec.status = "FAILED";
                rec.errorMessage = err;
                storage_.SaveAgentChatResponse(rec, allowedTokens);
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", err);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                out.blockedReasonEn = err;
                return out;
            }

            if (!IsEnglishAgentProse(body, allowedTokens))
            {
                rec.status = "LANGUAGE_BLOCKED";
                rec.errorMessage = "Response rejected by English-only product language gate (C06 D6).";
                storage_.SaveAgentChatResponse(rec, allowedTokens);
                std::string const blk = DisplayNameUtf8(CliFromKey(cliKey)) +
                    " response blocked: " + rec.errorMessage;
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", blk);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                out.blockedReasonEn = blk;
                return out;
            }

            rec.status = "ACCEPTED";
            rec.body = body;
            rec.bodyDigest = Sha256Utf8(body);
            storage_.SaveAgentChatResponse(rec, allowedTokens);
        }

        existingResponses = storage_.LoadAgentChatResponses(turn.turnId);
        if (existingResponses.size() != 3)
        {
            out.blockedReasonEn = "Incomplete three-agent response set; cannot synthesize.";
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            return out;
        }

        std::string respIdsJson = "[";
        std::string respMapBlock;
        for (std::size_t i = 0; i < existingResponses.size(); ++i)
        {
            if (i > 0) respIdsJson += ",";
            respIdsJson += "\"" + existingResponses[i].responseId + "\"";
            respMapBlock += "=== " + DisplayNameUtf8(CliFromKey(existingResponses[i].cliKey)) + " ===\n" +
                            existingResponses[i].body + "\n\n";
        }
        respIdsJson += "]";

        // ------------------------------------------------------------------
        // Step 2 & 3: Rotating Writer Draft + Two Peer Reviews (<= 1 revision)
        // ------------------------------------------------------------------
        std::vector<std::string> reviewers;
        for (char const* key : { "hermes", "kilo-code", "claude-code" })
        {
            if (turn.writerCli != key) reviewers.emplace_back(key);
        }

        for (int rev = 0; rev <= 1; ++rev)
        {
            auto drafts = storage_.LoadChatReplyDrafts(turn.turnId);
            std::optional<ChatReplyDraftRecord> currentDraft;
            for (auto const& d : drafts) if (d.revisionNum == rev) currentDraft = d;

            if (!currentDraft)
            {
                storage_.UpdateChatTurnState(turn.turnId, rev == 0 ? "DRAFTING" : "REVISING", "", rev);
                std::ostringstream wp;
                wp << "You are the designated rotating writer (" << DisplayNameUtf8(CliFromKey(turn.writerCli))
                   << ") for Turn " << turn.turnOrdinal << " in project \"" << project->displayName << "\".\n"
                   << "Draft ONE concise, faithful consolidated reply in plain English incorporating all three perspectives below.\n"
                   << "Output ONLY the final English reply text (no preamble).\n\n"
                   << "User message:\n" << contribution.body << "\n\n"
                   << "Three independent responses:\n" << respMapBlock;

                if (rev == 1)
                {
                    auto const prevDraft = drafts.back();
                    auto const prevReviews = storage_.LoadChatReplyReviews(prevDraft.draftId);
                    wp << "\nPrevious draft (sha256: " << prevDraft.bodyDigest << "):\n" << prevDraft.body << "\n\n"
                       << "Peer reviews received in full (revise to address blocking objections):\n";
                    for (auto const& rv : prevReviews)
                    {
                        wp << "- " << DisplayNameUtf8(CliFromKey(rv.reviewerCli)) << ": " << rv.disposition
                           << " | concerns: " << rv.concerns
                           << " | blocking_reason: " << rv.blockingReason << "\n";
                    }
                }

                std::string err, draftBody;
                if (!invokeOneCli(turn.writerCli, wp.str(), "WriterDraft", "draft-rev" + std::to_string(rev),
                                  err, draftBody))
                {
                    if (out.stopped)
                    {
                        storage_.UpdateChatTurnState(turn.turnId, "STOPPED", err, rev);
                        out.blockedReasonEn = err;
                    }
                    else if (out.paused)
                    {
                        storage_.UpdateChatTurnState(turn.turnId, "PAUSED", err, rev);
                        out.statusEn = err;
                    }
                    else
                    {
                        storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", err, rev);
                        out.blockedReasonEn = err;
                    }
                    out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                    return out;
                }
                if (!IsEnglishAgentProse(draftBody, allowedTokens))
                {
                    std::string const blk = DisplayNameUtf8(CliFromKey(turn.writerCli)) +
                        " consolidated draft blocked by English-only product language gate.";
                    storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", blk, rev);
                    out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                    out.blockedReasonEn = blk;
                    return out;
                }

                ChatReplyDraftRecord newDraft;
                newDraft.draftId = NewUuid();
                newDraft.turnId = turn.turnId;
                newDraft.projectId = projectId;
                newDraft.revisionNum = rev;
                newDraft.writerCli = turn.writerCli;
                newDraft.body = draftBody;
                newDraft.bodyDigest = Sha256Utf8(draftBody);
                newDraft.responseIdsJson = respIdsJson;
                storage_.SaveChatReplyDraft(newDraft, allowedTokens);
                currentDraft = newDraft;
            }

            // Collect both non-writer peer reviews for exact `currentDraft->bodyDigest`
            storage_.UpdateChatTurnState(turn.turnId, "REVIEWING", "", rev);
            auto existingReviews = storage_.LoadChatReplyReviews(currentDraft->draftId);

            bool anyBlocked = false;
            std::string blockingSummary;
            for (auto const& revKey : reviewers)
            {
                bool alreadyReviewed = std::any_of(existingReviews.begin(), existingReviews.end(),
                    [&](ChatReplyReviewRecord const& r) {
                        return r.reviewerCli == revKey && r.draftDigest == currentDraft->bodyDigest;
                    });
                if (alreadyReviewed) continue;

                std::ostringstream rp;
                rp << "You are a peer reviewer (" << DisplayNameUtf8(CliFromKey(revKey))
                   << ") reviewing the consolidated reply draft for Turn " << turn.turnOrdinal << ".\n"
                   << "Check faithfulness to the user's message, coverage of all three perspectives, unsupported claims, omissions, and preserved disagreement.\n"
                   << "Respond in English ONLY with a single JSON object matching:\n"
                   << "{\"disposition\":\"APPROVE\",\"concerns\":\"concise English note\",\"blocking_reason\":\"\"}\n"
                   << "or if blocking revision is required:\n"
                   << "{\"disposition\":\"BLOCK\",\"concerns\":\"concise English note\",\"blocking_reason\":\"explicit English reason\"}\n\n"
                   << "User message:\n" << contribution.body << "\n\n"
                   << "Three independent responses:\n" << respMapBlock
                   << "Draft to review (sha256: " << currentDraft->bodyDigest << "):\n" << currentDraft->body;

                std::string err, revOutput;
                if (!invokeOneCli(revKey, rp.str(), "PeerReview",
                                  "review-rev" + std::to_string(rev) + "-" + revKey, err, revOutput))
                {
                    if (out.stopped)
                    {
                        storage_.UpdateChatTurnState(turn.turnId, "STOPPED", err, rev);
                        out.blockedReasonEn = err;
                    }
                    else if (out.paused)
                    {
                        storage_.UpdateChatTurnState(turn.turnId, "PAUSED", err, rev);
                        out.statusEn = err;
                    }
                    else
                    {
                        storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", err, rev);
                        out.blockedReasonEn = err;
                    }
                    out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                    return out;
                }

                ParsedReview parsed = ParseReviewResponse(revOutput);
                if (!parsed.valid)
                {
                    std::string const blk = DisplayNameUtf8(CliFromKey(revKey)) +
                        " peer review blocked: " + parsed.parseError;
                    storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", blk, rev);
                    out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                    out.blockedReasonEn = blk;
                    return out;
                }
                if ((!parsed.concerns.empty() && !IsEnglishAgentProse(parsed.concerns, allowedTokens)) ||
                    (!parsed.blockingReason.empty() && !IsEnglishAgentProse(parsed.blockingReason, allowedTokens)))
                {
                    std::string const blk = DisplayNameUtf8(CliFromKey(revKey)) +
                        " peer review prose blocked by English-only product language gate.";
                    storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", blk, rev);
                    out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                    out.blockedReasonEn = blk;
                    return out;
                }

                ChatReplyReviewRecord revRec;
                revRec.reviewId = NewUuid();
                revRec.turnId = turn.turnId;
                revRec.draftId = currentDraft->draftId;
                revRec.draftDigest = currentDraft->bodyDigest;
                revRec.projectId = projectId;
                revRec.reviewerCli = revKey;
                revRec.disposition = parsed.approved ? "APPROVED" : "BLOCKED";
                revRec.concerns = parsed.concerns;
                revRec.blockingReason = parsed.blockingReason;
                storage_.SaveChatReplyReview(revRec, allowedTokens);

                if (!parsed.approved)
                {
                    anyBlocked = true;
                    if (!blockingSummary.empty()) blockingSummary += "; ";
                    blockingSummary += DisplayNameUtf8(CliFromKey(revKey)) + ": " + parsed.blockingReason;
                }
            }

            if (!anyBlocked)
            {
                // Re-check all stored reviews match APPROVED
                auto finalReviews = storage_.LoadChatReplyReviews(currentDraft->draftId);
                bool allApproved = (finalReviews.size() == 2) && std::all_of(finalReviews.begin(), finalReviews.end(),
                    [&](ChatReplyReviewRecord const& r) {
                        return r.draftDigest == currentDraft->bodyDigest && r.disposition == "APPROVED";
                    });
                if (allApproved)
                {
                    ConsolidatedChatReplyRecord reply = storage_.FinalizeConsolidatedReply(turn.turnId, allowedTokens);
                    out.completed = true;
                    out.reply = std::move(reply);
                    out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                    out.statusEn = "Three-agent consolidated reply finalized and verified.";
                    return out;
                }
            }

            if (rev == 1)
            {
                out.blockedReasonEn = "Turn blocked after maximum revision bound (1 revision): " + blockingSummary;
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn, rev);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }
        }

        out.blockedReasonEn = "Turn ended without final peer approval.";
        storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
        return out;
    }
}
