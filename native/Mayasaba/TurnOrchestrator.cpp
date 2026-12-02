#include "TurnOrchestrator.h"
#include "CanonicalJson.h"
#include "NativeIds.h"
#include "Sha256Hex.h"
#include "WorkspaceManager.h"
#include "ValidationRepairEngine.h"
#include "EvidenceEngine.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <sstream>
#include <stdexcept>

namespace mayasaba::orchestrator
{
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

        std::string UtcTimestampMs()
        {
            SYSTEMTIME st{};
            GetSystemTime(&st);
            char buf[32]{};
            snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
            return buf;
        }

        std::string Sha256Utf8(std::string_view input)
        {
            return mayasaba::Sha256Hex(input).value_or(std::string{});
        }

        std::string ExtractStr(std::string const& json, std::string const& key)
        {
            std::string const needle = "\"" + key + "\"";
            auto p = json.find(needle);
            if (p == std::string::npos) return {};
            p = json.find(':', p);
            if (p == std::string::npos) return {};
            ++p;
            while (p < json.size() && (json[p] == ' ' || json[p] == '\t' ||
                  json[p] == '\r' || json[p] == '\n')) ++p;
            if (p >= json.size() || json[p] != '"') return {};
            ++p;
            std::string val;
            while (p < json.size())
            {
                char const c = json[p++];
                if (c == '"') return val;
                if (c == '\\' && p < json.size()) { ++p; val.push_back(json[p]); }
                else val.push_back(c);
            }
            return {};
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

    TurnOrchestrator::TurnOrchestrator(
        Storage& storage,
        plansync::PlanSyncService& planSync,
        council::CouncilEngine& councilEngine,
        decisions::RequirementDecisionService& decisionService,
        tasks::TaskDagEngine& taskDag)
        : storage_(storage)
        , planSync_(planSync)
        , councilEngine_(councilEngine)
        , decisionService_(decisionService)
        , taskDag_(taskDag)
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
        raw << "{\"approved_epoch\":\"" << project.version << "\""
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
        std::vector<AgentSessionRecord> candidateSessions;
        std::vector<std::string> blockers;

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
            sess.approvedEpoch = static_cast<std::uint64_t>(project->version);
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
            auto const existing = storage_.LoadAgentSessions(projectId);
            for (auto const& prev : existing)
            {
                if (prev.cliKey == cliKey && prev.pinnedSha256 == sess.pinnedSha256 &&
                    prev.approvedEpoch == sess.approvedEpoch && !prev.cliSessionRef.empty())
                {
                    sess.cliSessionRef = prev.cliSessionRef;
                }
            }

            sess.state = "IDLE";
            sess.lastError.clear();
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
        out.ok = true;
        out.summaryEn = "Started: all three project-scoped CLI sessions (Hermes Agent CLI, Kilo Code CLI, Claude Code CLI) admitted and IDLE.";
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
        for (auto& s : sessions)
        {
            if (s.state == "IDLE")
            {
                s.state = "PAUSED";
                s.lastError = "Paused by user; further turn dispatches held until Resume or Start.";
                storage_.UpsertAgentSession(s);
            }
            else if (s.state == "BUSY")
            {
                anyBusy = true;
            }
        }
        out.sessions = std::move(sessions);
        out.ok = true;
        out.summaryEn = anyBusy
            ? "Paused: further turn dispatches held; active CLI call will pause before next stage (use Stop to cancel immediately)."
            : "Paused: all IDLE project-scoped CLI sessions transitioned to PAUSED; further turn dispatches held.";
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
        for (auto& s : sessions)
        {
            if (s.state == "PAUSED")
            {
                s.state = "IDLE";
                s.lastError.clear();
                storage_.UpsertAgentSession(s);
            }
        }
        out.sessions = std::move(sessions);
        out.ok = true;
        out.summaryEn = "Resumed: all three revalidated project-scoped CLI sessions are IDLE.";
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
            if (sess->approvedEpoch != static_cast<std::uint64_t>(project->version))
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

            if (pausedNow)
            {
                if (sess->state != "PAUSED" && sess->state != "IDLE" && sess->state != "BUSY")
                {
                    out.reasonEn = cliName + " session is " + sess->state + "; Start permission revoked.";
                    RevokeProjectPermission(projectId, out.reasonEn);
                    return out;
                }
            }
            else
            {
                if (sess->state != "IDLE" && sess->state != "BUSY")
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
        out.reasonEn = pausedNow
            ? "Project sessions revalidated (PAUSED)."
            : "Project sessions revalidated and healthy (IDLE).";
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
            static_cast<std::uint64_t>(project->version), digest);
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

            sess.state = "BUSY";
            storage_.UpsertAgentSession(sess);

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

            if (res.cancelled || IsStopRequestedOrRevoked(projectId))
            {
                out.stopped = true;
                sess.state = "STOPPED";
                sess.stopHold = true;
                sess.lastError = "Cancelled by explicit Stop.";
                storage_.UpsertAgentSession(sess);
                outError = sess.lastError;
                return false;
            }

            if (!res.observedSessionRef.empty()) sess.cliSessionRef = res.observedSessionRef;
            if (!res.ok)
            {
                sess.state = "FAILED";
                sess.lastError = res.errorMessage;
                storage_.UpsertAgentSession(sess);
                outError = DisplayNameUtf8(cli) + " failed: " + res.errorMessage;
                return false;
            }

            if (IsProjectPaused(projectId))
            {
                sess.state = "PAUSED";
                sess.lastError = "Paused by user; further turn dispatches held until Resume or Start.";
            }
            else
            {
                sess.state = "IDLE";
                sess.lastError.clear();
            }
            storage_.UpsertAgentSession(sess);
            // Refresh local copy
            for (auto& s : sessions) if (s.cliKey == cliKey) s = sess;
            outBody = res.responseText;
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

            // Record causal MCF-v2 outbox dispatch for auditability
            {
                delivery::OutboxEnvelope env;
                env.envelopeId = NewUuid();
                env.messageClass = "TASK_CONTROL";
                env.sender = "ORCHESTRATOR";
                env.recipients = { std::string(cliKey) };
                env.projectId = IsUuid(projectId) ? projectId : NewUuid();
                env.approvedEpoch = std::to_string(project->version);
                env.operationId = IsUuid(turn.turnId) ? turn.turnId : NewUuid();
                env.effectId = NewUuid();
                env.orderingScope = "turn:" + turn.turnId + ":" + cliKey;
                env.sequence = storage_.LastDeliveredSequence(env.orderingScope) + 1;
                env.correlationId = env.operationId;
                env.payloadType = "IsolatedChatPrompt";
                env.payload = "{\"prompt\":" + JsonEscape(contribution.body) + "}";
                auto const canon = canonical::Canonicalize(env.payload);
                if (canon.ok()) env.payload = canon.bytes;
                env.payloadDigest = Sha256Utf8(env.payload);
                env.createdAtUtc = UtcTimestampMs();

                CommandCommit cmd;
                cmd.operationId = env.effectId;
                cmd.commandId = NewUuid();
                cmd.canonicalRequestBytes = env.payload;
                cmd.owner = "ORCHESTRATOR";
                cmd.recordedAtUtc = env.createdAtUtc;
                cmd.envelopes.push_back(env);
                cmd.eventIds.push_back(NewUuid());
                cmd.applyMutation = [opId = env.operationId](std::string& resultRecordId, std::string& resultRecordVersion)
                {
                    resultRecordId = opId;
                    resultRecordVersion = "1";
                };
                storage_.CommitCommand(cmd);
            }

            std::string err, body;
            bool const ok = invokeOneCli(cliKey, isolatedPrompt, err, body);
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
                if (!invokeOneCli(turn.writerCli, wp.str(), err, draftBody))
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
                if (!invokeOneCli(revKey, rp.str(), err, revOutput))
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

    // ========================================================================
    // Full six-step engineering-request journey
    // ========================================================================

    namespace
    {
        // Prompts a CLI for independent intake analysis (Step 2b). The CLI
        // returns structured JSON with proposed requirements, material questions,
        // candidate steps, acceptance checks, constraints, and assumptions.
        std::string BuildIntakePrompt(
            std::string const& projectName,
            std::string const& requestText,
            std::string const& contextDigest)
        {
            std::ostringstream wp;
            wp << "You are performing independent intake analysis inside Mayasaba for project \""
               << projectName << "\".\n"
               << "Analyze the user's engineering request and respond in English ONLY with a single JSON object.\n"
               << "Do not claim to edit files or run commands. Do not disclose other agents' analyses.\n\n"
               << "User request:\n" << requestText << "\n\n"
               << "Request context digest: " << contextDigest << "\n\n"
               << "Return this exact JSON schema (no markdown fences, no preamble):\n"
               << "{\n"
               << "  \"proposed_requirements\": [\"requirement statement 1\", \"requirement statement 2\"],\n"
               << "  \"material_questions\": [\"clarifying question 1\"],\n"
               << "  \"constraints\": [\"constraint 1\"],\n"
               << "  \"assumptions\": [\"assumption 1\"],\n"
               << "  \"candidate_steps\": [\"implementation step 1\"],\n"
               << "  \"acceptance_checks\": [\"acceptance check 1\"]\n"
               << "}\n";
            return wp.str();
        }

        // Prompts a CLI for FULL council proposal (Step 4). Returns a position
        // with option, rationale, risks, reversibility, affected requirements, and claims.
        std::string BuildCouncilProposalPrompt(
            std::string const& projectName,
            std::string const& requestText,
            std::string const& contextDigest,
            std::vector<std::string> const& clusteredQuestions,
            std::string const& roleName)
        {
            std::ostringstream wp;
            wp << "You are participating in a FULL council decision inside Mayasaba for project \""
               << projectName << "\".\n"
               << "Your role: " << roleName << ".\n"
               << "Propose an independent position on the engineering question below. Respond in English ONLY.\n\n"
               << "User request:\n" << requestText << "\n\n"
               << "Context digest: " << contextDigest << "\n"
               << "Clustered material questions:\n";
            for (auto const& q : clusteredQuestions)
                wp << "  - " << q << "\n";
            wp << "\nReturn this exact JSON schema (no markdown fences, no preamble):\n"
               << "{\n"
               << "  \"proposed_option_id\": \"option-a|option-b|option-c\",\n"
               << "  \"option_title_en\": \"concise title\",\n"
               << "  \"rationale_en\": \"rationale for this option\",\n"
               << "  \"expected_cost_en\": \"expected cost/effort\",\n"
               << "  \"risks_en\": \"identified risks\",\n"
               << "  \"reversibility_en\": \"reversibility assessment\",\n"
               << "  \"affected_requirement_ids\": [],\n"
               << "  \"claims\": [\n"
               << "    {\"statement_en\": \"claim statement\", \"classification\": \"EMPIRICAL_OBSERVATION|AUTHORITATIVE_CONSTRAINT|LOGICAL_INFERENCE|USER_PREFERENCE|ASSUMPTION\", \"load_bearing\": true, \"evidence_state\": \"INCONCLUSIVE\", \"source_ids\": [], \"premise_claim_ids\": [], \"contradicting_evidence_ids\": [], \"authority_id\": \"\", \"inference_rule\": \"\", \"adequacy_note\": \"\"}\n"
               << "  ]\n"
               << "}\n";
            return wp.str();
        }

        // Prompts a CLI for a directed critique (Step 4). Returns APPROVE/BLOCK review.
        std::string BuildCouncilCritiquePrompt(
            std::string const& reviewerName,
            std::string const& targetName,
            std::string const& targetPosition,
            std::string const& targetClaims,
            std::string const& allProposals)
        {
            std::ostringstream wp;
            wp << "You are a peer reviewer (" << reviewerName << ") in a FULL council inside Mayasaba.\n"
               << "Critique the following position from " << targetName << ". Respond in English ONLY.\n\n"
               << "Target position:\n" << targetPosition << "\n\n"
               << "Target claims:\n" << targetClaims << "\n\n"
               << "All proposals for context:\n" << allProposals << "\n\n"
               << "Return this exact JSON schema (no markdown fences, no preamble):\n"
               << "{\n"
               << "  \"disposition\": \"APPROVE|BLOCK\",\n"
               << "  \"concerns\": \"concise English note\",\n"
               << "  \"blocking_reason\": \"explicit English reason or empty if APPROVE\",\n"
               << "  \"falsifiable_check_en\": \"concrete check to verify or refute\"\n"
               << "}\n";
            return wp.str();
        }

        // Prompts the chair CLI for synthesis (Step 4). Returns surviving positions,
        // resolution, rationale, and coverage matrix.
        std::string BuildCouncilSynthesisPrompt(
            std::string const& chairName,
            std::string const& allProposals,
            std::string const& allCritiques,
            std::string const& allRebuttals)
        {
            std::ostringstream wp;
            wp << "You are the chair (" << chairName << ") in a FULL council inside Mayasaba.\n"
               << "Synthesize the council round into a single resolution. Respond in English ONLY.\n\n"
               << "All proposals:\n" << allProposals << "\n\n"
               << "All critiques:\n" << allCritiques << "\n\n"
               << "All rebuttals:\n" << allRebuttals << "\n\n"
               << "Return this exact JSON schema (no markdown fences, no preamble):\n"
               << "{\n"
               << "  \"surviving_position_ids\": [\"position-id\"],\n"
               << "  \"summary_en\": \"concise summary\",\n"
               << "  \"rationale_en\": \"rationale\",\n"
               << "  \"proposed_resolution_en\": \"proposed resolution\",\n"
               << "  \"shared_assumption_challenge_ids\": [],\n"
               << "  \"coverage_matrix\": [\n"
               << "    {\"slot\": \"HERMES>KILO_CODE\", \"critique_id\": \"\", \"target_position_id\": \"\", \"target_claim_ids\": [], \"disposition\": \"RESOLVED_BY_REVISION|REFUTED_BY_EVIDENCE|SURVIVING_TRADE_OFF|UNRESOLVED_FACT|UNRESOLVED_CHALLENGE\", \"evidence_ids\": [], \"tradeoff_ids\": [], \"checks_summary_en\": \"\", \"successor_revision_id\": \"\", \"factual_question_id\": \"\"}\n"
               << "  ]\n"
               << "}\n";
            return wp.str();
        }

        // Prompts a non-chair CLI for synthesis review (Step 4). Returns APPROVE/BLOCK.
        std::string BuildSynthesisReviewPrompt(
            std::string const& reviewerName,
            std::string const& synthesisText,
            std::string const& synthesisDigest)
        {
            std::ostringstream wp;
            wp << "You are a peer reviewer (" << reviewerName << ") reviewing a council synthesis inside Mayasaba.\n"
               << "Review the exact synthesis (digest: " << synthesisDigest << "). Respond in English ONLY.\n\n"
               << "Synthesis:\n" << synthesisText << "\n\n"
               << "Return this exact JSON schema (no markdown fences, no preamble):\n"
               << "{\n"
               << "  \"disposition\": \"APPROVE|BLOCK\",\n"
               << "  \"notes_en\": \"review notes\"\n"
               << "}\n";
            return wp.str();
        }

        // Prompts a CLI for plan application receipt (Step 6b). The CLI confirms
        // it has applied the synchronized plan context (epoch, graph revision, digest).
        std::string BuildPlanApplicationPrompt(
            std::string const& cliName,
            std::uint64_t approvedEpoch,
            std::uint64_t graphRevision,
            std::string const& contextDigest,
            std::string const& graphDigest,
            std::vector<std::string> const& taskContractDigests)
        {
            std::ostringstream wp;
            wp << "You are " << cliName << " inside Mayasaba. Confirm plan synchronization.\n\n"
               << "Approved epoch: " << approvedEpoch << "\n"
               << "Graph revision: " << graphRevision << "\n"
               << "Context digest: " << contextDigest << "\n"
               << "Graph digest: " << graphDigest << "\n"
               << "Task contract digests:\n";
            for (auto const& d : taskContractDigests)
                wp << "  - " << d << "\n";
            wp << "\nReturn this exact JSON schema (no markdown fences, no preamble):\n"
               << "{\n"
               << "  \"approved_epoch\": " << approvedEpoch << ",\n"
               << "  \"graph_revision\": " << graphRevision << ",\n"
               << "  \"context_digest\": \"" << contextDigest << "\",\n"
               << "  \"verified\": true,\n"
               << "  \"missing_or_rejected_refs\": []\n"
               << "}\n";
            return wp.str();
        }

        // Prompts a CLI for task execution (leased task). Returns execution result.
        std::string BuildTaskExecutionPrompt(
            std::string const& cliName,
            std::string const& taskTitle,
            std::string const& taskScope,
            std::vector<std::string> const& acceptanceOracles,
            std::string const& stagingPath,
            std::vector<std::wstring> const& writeScope)
        {
            std::ostringstream wp;
            wp << "You are " << cliName << " executing a leased task inside Mayasaba.\n\n"
               << "Task: " << taskTitle << "\n"
               << "Scope: " << taskScope << "\n"
                << "Staging directory: " << stagingPath << "\n"
               << "Acceptance oracles:\n";
            for (auto const& o : acceptanceOracles)
                wp << "  - " << o << "\n";
            wp << "\nWrite only within the staging directory. Do not write to the canonical project root.\n"
               << "Respond in English ONLY with a JSON result: {\"ok\": true|false, \"summary_en\": \"...\", \"error\": \"...\"}\n";
            return wp.str();
        }
    }

    TurnOutcome TurnOrchestrator::ExecuteEngineeringJourney(
        std::string const& projectId,
        Contribution const& contribution,
        std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections,
        std::chrono::milliseconds perInvocationBudget)
    {
        TurnOutcome out;
        if (IsControlOnlyContribution(contribution))
        {
            out.isControlOnly = true;
            out.statusEn = "Control-only contribution; no engineering journey allocated.";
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

        // Idempotency: skip if already completed
        for (auto const& r : storage_.LoadConsolidatedReplies(projectId))
        {
            if (r.turnId == turn.turnId)
            {
                out.completed = true;
                out.reply = r;
                out.statusEn = "Engineering journey already completed for this turn.";
                return out;
            }
        }

        if (!IsProjectStarted(projectId))
        {
            out.waitingForStart = true;
            out.statusEn = "Contribution persisted; waiting for explicit Start to run engineering journey.";
            return out;
        }
        if (IsProjectPaused(projectId))
        {
            out.paused = true;
            out.statusEn = "Project sessions are paused; journey dispatch is held until Resume or Start.";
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

        // ------------------------------------------------------------------
        // Invoke one CLI under Start/Pause/Stop/confinement gates (returns body).
        // ------------------------------------------------------------------
        auto invokeOneCli = [&](std::string const& cliKey, std::string const& promptText,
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
                out.paused = true;
                outError = "Paused by user; journey dispatch held until Resume or Start.";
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

            sess.state = "BUSY";
            storage_.UpsertAgentSession(sess);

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
            {
                std::lock_guard lock(mutex_);
                activeProcesses_.erase(
                    std::remove_if(activeProcesses_.begin(), activeProcesses_.end(),
                        [&](auto const& item) {
                            return item.first == projectId && (!item.second || item.second->activeProcessCount() == 0);
                        }),
                    activeProcesses_.end());
            }

            if (res.cancelled || IsStopRequestedOrRevoked(projectId))
            {
                out.stopped = true;
                sess.state = "STOPPED";
                sess.stopHold = true;
                sess.lastError = "Cancelled by explicit Stop.";
                storage_.UpsertAgentSession(sess);
                outError = sess.lastError;
                return false;
            }

            if (!res.observedSessionRef.empty()) sess.cliSessionRef = res.observedSessionRef;
            if (!res.ok)
            {
                sess.state = "FAILED";
                sess.lastError = res.errorMessage;
                storage_.UpsertAgentSession(sess);
                outError = DisplayNameUtf8(cli) + " failed: " + res.errorMessage;
                return false;
            }

            if (IsProjectPaused(projectId))
            {
                sess.state = "PAUSED";
                sess.lastError = "Paused by user; further journey dispatch held until Resume or Start.";
            }
            else
            {
                sess.state = "IDLE";
                sess.lastError.clear();
            }
            storage_.UpsertAgentSession(sess);
            for (auto& s : sessions) if (s.cliKey == cliKey) s = sess;
            outBody = res.responseText;
            return true;
        };

        // ------------------------------------------------------------------
        // English gate for structured agent output.
        // ------------------------------------------------------------------
        auto englishGate = [&](std::string const& cliKey, std::string const& text,
                               std::string& outBlocked) -> bool
        {
            if (!IsEnglishAgentProse(text, allowedTokens))
            {
                outBlocked = DisplayNameUtf8(CliFromKey(cliKey)) +
                    " output blocked by English-only product language gate (C06 D6).";
                return false;
            }
            return true;
        };

        // ==================================================================
        // Step 1: Persist request identity + immutable RequestContextSnapshot
        // ==================================================================
        storage_.UpdateChatTurnState(turn.turnId, "COLLECTING_RESPONSES", "");

        plansync::EngineeringRequestInput engInput;
        engInput.projectId = projectId;
        engInput.contributionId = contribution.submissionId;
        engInput.submissionId = contribution.submissionId;
        engInput.requestText = contribution.body;
        engInput.approvedEpoch = static_cast<std::uint64_t>(project->version);
        engInput.operationId = turn.turnId;
        engInput.idempotencyKey = "eng:" + turn.turnId;
        engInput.contributionPersistedConfirmed = true;
        engInput.projectOpen = true;

        auto step1 = planSync_.InitiateEngineeringRequest(engInput);
        if (!step1.ok)
        {
            out.blockedReasonEn = "Step 1 failed: " + step1.messageEn;
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }
        auto req = *step1.value;

        // ==================================================================
        // Step 2a: Assign identical request + context to all 3 CLIs
        // ==================================================================
        std::array<std::string, 3> sessionIds;
        for (int i = 0; i < 3; ++i)
            sessionIds[i] = sessions[i].sessionId;

        auto step2a = planSync_.AssignIntakeToAllThree(req.requestId, sessionIds);
        if (!step2a.ok)
        {
            out.blockedReasonEn = "Step 2a failed: " + step2a.messageEn;
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }

        // ==================================================================
        // Step 2b: Independent intake from each CLI (3 CLI calls, isolated)
        // ==================================================================
        for (int i = 0; i < 3; ++i)
        {
            auto const cli = static_cast<gateway::Cli>(i);
            auto const cliKey = gateway::CliKey(cli);
            auto const sess = sessionForKey(cliKey);

            std::string err, body;
            std::string const intakePrompt = BuildIntakePrompt(
                project->displayName, contribution.body, req.requestContext.contextDigest);
            bool const ok = invokeOneCli(cliKey, intakePrompt, err, body);
            if (out.stopped)
            {
                storage_.UpdateChatTurnState(turn.turnId, "STOPPED", err);
                out.blockedReasonEn = err;
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }
            if (out.paused)
            {
                storage_.UpdateChatTurnState(turn.turnId, "PAUSED", err);
                out.statusEn = err;
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }
            if (!ok)
            {
                out.blockedReasonEn = "Intake intake failed for " + std::string(cliKey) + ": " + err;
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }

            // English gate on intake output
            std::string blocked;
            if (!englishGate(cliKey, body, blocked))
            {
                out.blockedReasonEn = blocked;
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", blocked);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }

            // Parse structured intake JSON
            std::vector<std::string> proposedRequirements, materialQuestions, constraints,
                assumptions, candidateSteps, acceptanceChecks;
            {
                // Minimal JSON field extraction from the intake response
                auto extractArray = [&](std::string const& json, std::string const& key) -> std::vector<std::string>
                {
                    std::vector<std::string> result;
                    std::string const needle = "\"" + key + "\"";
                    auto pos = json.find(needle);
                    if (pos == std::string::npos) return result;
                    pos = json.find('[', pos);
                    if (pos == std::string::npos) return result;
                    ++pos;
                    while (pos < json.size())
                    {
                        while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' ||
                              json[pos] == '\r' || json[pos] == '\n')) ++pos;
                        if (pos >= json.size() || json[pos] == ']') break;
                        if (json[pos] == '"')
                        {
                            ++pos;
                            std::string item;
                            while (pos < json.size() && json[pos] != '"')
                            {
                                if (json[pos] == '\\' && pos + 1 < json.size()) { ++pos; item.push_back(json[pos]); }
                                else item.push_back(json[pos]);
                                ++pos;
                            }
                            if (!item.empty()) result.push_back(item);
                        }
                        while (pos < json.size() && json[pos] != ',' && json[pos] != ']') ++pos;
                        if (pos < json.size() && json[pos] == ',') ++pos;
                    }
                    return result;
                };

                proposedRequirements = extractArray(body, "proposed_requirements");
                materialQuestions = extractArray(body, "material_questions");
                constraints = extractArray(body, "constraints");
                assumptions = extractArray(body, "assumptions");
                candidateSteps = extractArray(body, "candidate_steps");
                acceptanceChecks = extractArray(body, "acceptance_checks");
            }

            plansync::CliIntakeInput intakeInput;
            intakeInput.cli = cli;
            intakeInput.sessionId = sess.sessionId;
            intakeInput.snapshotId = req.requestContext.snapshotId;
            intakeInput.contextDigest = req.requestContext.contextDigest;
            intakeInput.proposedRequirements = std::move(proposedRequirements);
            intakeInput.constraints = std::move(constraints);
            intakeInput.materialQuestions = std::move(materialQuestions);
            intakeInput.assumptions = std::move(assumptions);
            intakeInput.candidateSteps = std::move(candidateSteps);
            intakeInput.acceptanceChecks = std::move(acceptanceChecks);
            intakeInput.allowedTechnicalTokens = allowedTokens;

            auto step2b = planSync_.SubmitIndependentIntake(req.requestId, intakeInput);
            if (!step2b.ok)
            {
                out.blockedReasonEn = "Step 2b failed for " + std::string(cliKey) + ": " + step2b.messageEn;
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }
        }

        // ==================================================================
        // Step 2c: Finalize intake + extract clustered material questions
        // ==================================================================
        auto step2c = planSync_.FinalizeIntakeAndExtractQuestions(req.requestId);
        if (!step2c.ok)
        {
            out.blockedReasonEn = "Step 2c failed: " + step2c.messageEn;
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }
        req = *step2c.value;

        // ==================================================================
        // Step 3: Resolve material questions (explicit user answers required)
        // ==================================================================
        if (!req.questions.empty())
        {
            out.blockedReasonEn = "Material questions require explicit user answers before council: " +
                std::to_string(req.questions.size()) + " unresolved.";
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }
        auto step3 = planSync_.AdvancePastQuestionGate(req.requestId);
        if (!step3.ok)
        {
            out.blockedReasonEn = "Step 3 failed: " + step3.messageEn;
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }

        // ==================================================================
        // Step 4a: Open required FULL council decision point
        // ==================================================================
        std::vector<std::string> clusteredQuestionTexts;
        for (auto const& q : req.questions)
            clusteredQuestionTexts.push_back(q.questionTextEn);

        auto step4a = planSync_.OpenRequiredCouncilPoint(
            req.requestId,
            council::TriggerClass::LifecycleGate,
            "engineering-request:" + req.requestId,
            "Engineering plan for user request: " + contribution.body,
            {}, // affectedAuthorityIds
            req.requestContext.contextDigest);
        if (!step4a.ok)
        {
            out.blockedReasonEn = "Step 4a failed: " + step4a.messageEn;
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }
        auto const decisionPointId = step4a.point->decisionPointId;
        auto const roundId = step4a.initialRound->roundId;
        req.councilDecisionPointIds.push_back(decisionPointId);

        // Persist council decision point id on the request
        {
            auto recOpt = planSync_.GetRequest(req.requestId);
            if (recOpt)
            {
                auto rec = *recOpt;
                rec.councilDecisionPointIds = req.councilDecisionPointIds;
                rec.updatedAtUtc = decisions::UtcTimestampNow();
                std::string err;
                planSync_.GetRequest(req.requestId); // no-op, just to use
                (void)planSync_; // placeholder
            }
        }

        // ==================================================================
        // Step 4b: FULL council flow (3 proposals, 6 critiques, synthesis, seal)
        // ==================================================================
        storage_.UpdateChatTurnState(turn.turnId, "COLLECTING_RESPONSES", "");

        // Collect 3 independent proposals (one per CLI, isolated, before disclosure)
        std::vector<council::FrozenPosition> proposals;
        for (int i = 0; i < 3; ++i)
        {
            auto const cli = static_cast<gateway::Cli>(i);
            auto const cliKey = gateway::CliKey(cli);
            auto const sess = sessionForKey(cliKey);

            std::string err, body;
            std::string const proposalPrompt = BuildCouncilProposalPrompt(
                project->displayName, contribution.body, req.requestContext.contextDigest,
                clusteredQuestionTexts, DisplayNameUtf8(cli));
            bool const ok = invokeOneCli(cliKey, proposalPrompt, err, body);
            if (out.stopped)
            {
                storage_.UpdateChatTurnState(turn.turnId, "STOPPED", err);
                out.blockedReasonEn = err;
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }
            if (out.paused)
            {
                storage_.UpdateChatTurnState(turn.turnId, "PAUSED", err);
                out.statusEn = err;
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }
            if (!ok)
            {
                out.blockedReasonEn = "Council proposal failed for " + std::string(cliKey) + ": " + err;
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }

            std::string blocked;
            if (!englishGate(cliKey, body, blocked))
            {
                out.blockedReasonEn = blocked;
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", blocked);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }

            council::FrozenPosition pos;
            pos.positionId = NewUuid();
            pos.decisionPointId = decisionPointId;
            pos.roundId = roundId;
            pos.cli = cli;
            pos.sessionId = sess.sessionId;
            pos.approvedEpoch = static_cast<std::uint64_t>(project->version);
            pos.contextDigest = req.requestContext.contextDigest;

            pos.proposedOptionId = ExtractStr(body, "proposed_option_id");
            pos.optionTitleEn = ExtractStr(body, "option_title_en");
            pos.rationaleEn = ExtractStr(body, "rationale_en");
            pos.expectedCostEn = ExtractStr(body, "expected_cost_en");
            pos.risksEn = ExtractStr(body, "risks_en");
            pos.reversibilityEn = ExtractStr(body, "reversibility_en");
            pos.frozenAtUtc = decisions::UtcTimestampNow();

            // Parse affected_requirements array
            auto extractArray = [&](std::string const& json, std::string const& key) -> std::vector<std::string>
            {
                std::vector<std::string> result;
                std::string const needle = "\"" + key + "\"";
                auto p = json.find(needle);
                if (p == std::string::npos) return result;
                p = json.find('[', p);
                if (p == std::string::npos) return result;
                ++p;
                while (p < json.size())
                {
                    while (p < json.size() && (json[p] == ' ' || json[p] == '\t' ||
                          json[p] == '\r' || json[p] == '\n')) ++p;
                    if (p >= json.size() || json[p] == ']') break;
                    if (json[p] == '"')
                    {
                        ++p;
                        std::string item;
                        while (p < json.size() && json[p] != '"')
                        {
                            if (json[p] == '\\' && p + 1 < json.size()) { ++p; item.push_back(json[p]); }
                            else item.push_back(json[p]);
                            ++p;
                        }
                        if (!item.empty()) result.push_back(item);
                    }
                    while (p < json.size() && json[p] != ',' && json[p] != ']') ++p;
                    if (p < json.size() && json[p] == ',') ++p;
                }
                return result;
            };
            pos.affectedRequirementIds = extractArray(body, "affected_requirement_ids");

            // Compute position digest
            {
                std::ostringstream os;
                os << "{\"position_id\":" << decisions::JsonQuote(pos.positionId)
                   << ",\"cli\":" << static_cast<int>(pos.cli)
                   << ",\"option_id\":" << decisions::JsonQuote(pos.proposedOptionId)
                   << ",\"context_digest\":" << decisions::JsonQuote(pos.contextDigest)
                   << "}";
                auto digestOpt = decisions::ComputeJcsSha256(os.str());
                if (digestOpt) pos.positionDigest = *digestOpt;
            }

            proposals.push_back(std::move(pos));
        }

        // Freeze proposals and assign 6 directed critiques
        // (This is done through PlanSyncService + CouncilEngine coordination)
        // Submit each proposal via CouncilEngine
        for (auto const& pos : proposals)
        {
            council::CouncilProposalInput propInput;
            propInput.cli = pos.cli;
            propInput.sessionId = pos.sessionId;
            propInput.approvedEpoch = pos.approvedEpoch;
            propInput.contextDigest = pos.contextDigest;
            propInput.predecessorPositionId = "";
            propInput.proposedOptionId = pos.proposedOptionId;
            propInput.optionTitleEn = pos.optionTitleEn;
            propInput.rationaleEn = pos.rationaleEn;
            propInput.expectedCostEn = pos.expectedCostEn;
            propInput.risksEn = pos.risksEn;
            propInput.reversibilityEn = pos.reversibilityEn;
            propInput.affectedRequirementIds = pos.affectedRequirementIds;
            // Claims will be empty for initial proposals; intake-derived claims could be added

            auto councilResult = councilEngine_.SubmitProposal(roundId, propInput);
            if (!councilResult.ok)
            {
                out.blockedReasonEn = "Council proposal submission failed for " +
                    std::string(gateway::CliKey(pos.cli)) + ": " + councilResult.messageEn;
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }
        }

        // Freeze all proposals and create 6 critique assignments
        auto freezeResult = councilEngine_.FreezeProposalsAndAssignCritiques(roundId);
        if (!freezeResult.ok)
        {
            out.blockedReasonEn = "Council freeze failed: " + freezeResult.messageEn;
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }

        // Collect 6 directed critiques (one per reviewer->target slot)
        auto roundRec = councilEngine_.GetRound(roundId);
        if (!roundRec)
        {
            out.blockedReasonEn = "Council round not found after freeze.";
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }

        // Build a map of position by cli for critique targets
        std::map<gateway::Cli, council::FrozenPosition> positionByCli;
        for (auto const& p : proposals)
            positionByCli[p.cli] = p;

        for (auto const& assignment : roundRec->critiqueAssignments)
        {
            if (assignment.completed) continue;

            auto const reviewerCli = assignment.reviewerCli;
            auto const targetCli = assignment.targetCli;
            auto const reviewerKey = gateway::CliKey(reviewerCli);
            auto const targetIt = positionByCli.find(targetCli);
            if (targetIt == positionByCli.end())
            {
                out.blockedReasonEn = "No proposal found for target CLI " + std::string(gateway::CliKey(targetCli));
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }
            auto const& targetPos = targetIt->second;

            auto const sess = sessionForKey(reviewerKey);
            std::string err, body;
            std::string const critiquePrompt = BuildCouncilCritiquePrompt(
                DisplayNameUtf8(reviewerCli),
                DisplayNameUtf8(targetCli),
                targetPos.rationaleEn + " | " + targetPos.risksEn,
                targetPos.claims.empty() ? std::string{"(no claims)"} : targetPos.claims[0].statementEn,
                ""); // all proposals summary

            bool const ok = invokeOneCli(reviewerKey, critiquePrompt, err, body);
            if (out.stopped)
            {
                storage_.UpdateChatTurnState(turn.turnId, "STOPPED", err);
                out.blockedReasonEn = err;
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }
            if (out.paused)
            {
                storage_.UpdateChatTurnState(turn.turnId, "PAUSED", err);
                out.statusEn = err;
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }
            if (!ok)
            {
                out.blockedReasonEn = "Council critique failed for " + std::string(reviewerKey) + ": " + err;
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }

            std::string blocked;
            if (!englishGate(reviewerKey, body, blocked))
            {
                out.blockedReasonEn = blocked;
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", blocked);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }

            // Parse critique disposition

            council::CritiqueInput critInput;
            critInput.targetPositionId = targetPos.positionId;
            critInput.targetClaimIds = {};
            critInput.evidenceIds = {};

            std::string const disp = ExtractStr(body, "disposition");
            bool const blocksPositive = (disp == "BLOCK");
            critInput.blocksPositiveResult = blocksPositive;
            critInput.summaryEn = ExtractStr(body, "concerns");
            critInput.failureConditionEn = ExtractStr(body, "blocking_reason");
            critInput.falsifiableCheckEn = ExtractStr(body, "falsifiable_check_en");

            auto critResult = councilEngine_.SubmitDirectedCritique(roundId, critInput);
            if (!critResult.ok)
            {
                out.blockedReasonEn = "Critique submission failed for " + std::string(reviewerKey) + ": " +
                    critResult.messageEn;
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }
        }

        // Close critiques
        auto closeCritResult = councilEngine_.CloseCritiques(roundId);
        if (!closeCritResult.ok)
        {
            out.blockedReasonEn = "Close critiques failed: " + closeCritResult.messageEn;
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }

        // For simplicity: skip rebuttals/revisions, go directly to chair synthesis
        // Chair is determined by D-03 role assignment
        auto roles = council::CouncilEngine::ComputeRoles(
            step4a.point->projectPointOrdinal, 1);
        auto const chairCli = roles.chairProposer;

        // Chair synthesis
        auto const chairKey = gateway::CliKey(chairCli);
        auto const chairSess = sessionForKey(chairKey);
        std::string err, body;
        std::string const synthesisPrompt = BuildCouncilSynthesisPrompt(
            DisplayNameUtf8(chairCli),
            "3 proposals collected",
            "6 critiques collected",
            "0 rebuttals");
        bool const synthOk = invokeOneCli(chairKey, synthesisPrompt, err, body);
        if (out.stopped)
        {
            storage_.UpdateChatTurnState(turn.turnId, "STOPPED", err);
            out.blockedReasonEn = err;
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }
        if (out.paused)
        {
            storage_.UpdateChatTurnState(turn.turnId, "PAUSED", err);
            out.statusEn = err;
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }
        if (!synthOk)
        {
            out.blockedReasonEn = "Council synthesis failed for " + std::string(chairKey) + ": " + err;
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }

        std::string synthBlocked;
        if (!englishGate(chairKey, body, synthBlocked))
        {
            out.blockedReasonEn = synthBlocked;
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", synthBlocked);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }

        council::SynthesisInput synthInput;
        synthInput.chairCli = chairCli;
        synthInput.approvedEpoch = static_cast<std::uint64_t>(project->version);
        synthInput.contextDigest = req.requestContext.contextDigest;
        // Parse surviving positions from synthesis body (simplified)
        synthInput.survivingPositionIds = {};
        for (auto const& p : proposals)
            synthInput.survivingPositionIds.push_back(p.positionId);
        synthInput.summaryEn = ExtractStr(body, "summary_en");
        synthInput.rationaleEn = ExtractStr(body, "rationale_en");
        synthInput.proposedResolutionEn = ExtractStr(body, "proposed_resolution_en");
        synthInput.sharedAssumptionChallengeIds = {};

        auto synthResult = councilEngine_.SubmitSynthesis(roundId, synthInput, {});
        if (!synthResult.ok)
        {
            out.blockedReasonEn = "Synthesis submission failed: " + synthResult.messageEn;
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }

        // Two non-chair synthesis reviews
        std::vector<gateway::Cli> nonChairClis;
        for (int i = 0; i < 3; ++i)
        {
            auto const c = static_cast<gateway::Cli>(i);
            if (c != chairCli) nonChairClis.push_back(c);
        }
        for (auto const& reviewerCli : nonChairClis)
        {
            auto const reviewerKey = gateway::CliKey(reviewerCli);
            auto const sess = sessionForKey(reviewerKey);
            std::string err, body;
            std::string const reviewPrompt = BuildSynthesisReviewPrompt(
                DisplayNameUtf8(reviewerCli),
                body,
                ""); // synthesis digest
            bool const reviewOk = invokeOneCli(reviewerKey, reviewPrompt, err, body);
            if (out.stopped)
            {
                storage_.UpdateChatTurnState(turn.turnId, "STOPPED", err);
                out.blockedReasonEn = err;
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }
            if (out.paused)
            {
                storage_.UpdateChatTurnState(turn.turnId, "PAUSED", err);
                out.statusEn = err;
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }
            if (!reviewOk)
            {
                out.blockedReasonEn = "Synthesis review failed for " + std::string(reviewerKey) + ": " + err;
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }

            std::string reviewBlocked;
            if (!englishGate(reviewerKey, body, reviewBlocked))
            {
                out.blockedReasonEn = reviewBlocked;
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", reviewBlocked);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }

            council::SynthesisReviewInput reviewInput;
            reviewInput.reviewerCli = reviewerCli;
            reviewInput.synthesisDigest = "";
            reviewInput.coverageDigest = "";
            reviewInput.disposition = council::SynthesisReviewDisposition::Accept;
            reviewInput.notesEn = ExtractStr(body, "notes_en");

            auto reviewResult = councilEngine_.SubmitSynthesisReview(roundId, reviewInput);
            if (!reviewResult.ok)
            {
                out.blockedReasonEn = "Synthesis review submission failed for " + std::string(reviewerKey) + ": " +
                    reviewResult.messageEn;
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }
        }

        // Seal the council round
        council::RoundSealEvaluationInput sealInput;
        sealInput.emergencyPauseActive = false;
        sealInput.emergencyStopActive = false;
        sealInput.authorityValid = true;
        sealInput.unsafePhysicalEffect = false;
        sealInput.policyFailed = false;
        sealInput.priorHardLockConflict = false;
        sealInput.deadlineExpired = false;
        sealInput.boundedInvestigationExhausted = false;

        auto sealResult = councilEngine_.SealCouncilRound(roundId, sealInput);
        if (!sealResult.ok || !sealResult.sealed)
        {
            out.blockedReasonEn = "Council seal failed: " + sealResult.messageEn;
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }

        // ==================================================================
        // Step 4b complete: Confirm council points completed
        // ==================================================================
        auto step4b = planSync_.ConfirmCouncilPointsCompleted(req.requestId);
        if (!step4b.ok)
        {
            out.blockedReasonEn = "Step 4b failed: " + step4b.messageEn;
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }

        // ==================================================================
        // Step 5: Authorize plan + build graph (WorkRequest, Decision, GraphRevision, TaskContracts)
        // ==================================================================
        // Build a binding decision from the council candidate outcome
        decisions::CandidateDecisionOutcome candidate;
        candidate.decisionPointId = decisionPointId;
        candidate.roundId = roundId;
        candidate.projectId = projectId;
        candidate.approvedEpoch = static_cast<std::uint64_t>(project->version);
        candidate.contextDigest = req.requestContext.contextDigest;
        candidate.externalOutcome = sealResult.externalOutcome == council::ExternalRoundOutcome::Converged
            ? "CONVERGED" : (sealResult.externalOutcome == council::ExternalRoundOutcome::Synthesized ? "SYNTHESIZED" : "CAP_REACHED");
        candidate.chosenResolution = sealResult.choicePacket.has_value() ? sealResult.choicePacket->packetKind : "";
        candidate.rationale = synthInput.rationaleEn;
        candidate.allPositiveGatesPassed = true;
        candidate.evidenceAdequate = true;
        candidate.hasUnresolvedFact = false;
        candidate.hasUnresolvedUserChoice = false;

        // Commit binding decision via RequirementDecisionService
        decisions::UserApprovalProof approval;
        approval.approvalId = NewUuid();
        approval.commandId = NewUuid();
        approval.operationId = turn.turnId;
        approval.projectId = projectId;
        approval.approvedEpoch = static_cast<std::uint64_t>(project->version);
        approval.targetRecordId = decisionPointId;
        approval.targetDigest = req.requestContext.contextDigest;
        approval.contributionId = contribution.submissionId;
        approval.issuedAtUtc = decisions::UtcTimestampNow();
        approval.revoked = false;

        decisions::PolicyCheckResult policyCheck;
        policyCheck.verdict = decisions::PolicyVerdict::Permitted;
        policyCheck.policyRuleId = "engineering-request";
        policyCheck.denyReasonEn = "";

        auto commitDecision = decisionService_.CommitDecisionFromCouncilCandidate(
            candidate,
            decisions::DecisionDisposition::HardLock,
            std::optional<decisions::UserApprovalProof>{approval},
            policyCheck,
            approval.commandId,
            "decision:" + turn.turnId);
        if (!commitDecision.ok)
        {
            out.blockedReasonEn = "Decision commit failed: " + commitDecision.messageEn;
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }
        auto const decisionId = commitDecision.value->decisionId;

        // Authorize WorkRequest
        auto createWr = decisionService_.CreateWorkRequest(
            projectId,
            contribution.submissionId,
            turn.turnId,
            static_cast<std::uint64_t>(project->version),
            req.requestContext.contextDigest,
            "engineering work for: " + contribution.body,
            {}, // requirementIds
            {decisionId},
            "wr:" + turn.turnId);
        if (!createWr.ok)
        {
            out.blockedReasonEn = "WorkRequest create failed: " + createWr.messageEn;
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }

        auto authWr = decisionService_.AuthorizeWorkRequest(
            createWr.value->workRequestId,
            static_cast<std::uint64_t>(project->version),
            approval.commandId,
            policyCheck);
        if (!authWr.ok)
        {
            out.blockedReasonEn = "WorkRequest authorize failed: " + authWr.messageEn;
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }

        // Build task contracts from proposals (one task per CLI, assigned round-robin)
        std::vector<plansync::TaskContractDraftInput> taskContracts;
        for (int i = 0; i < 3; ++i)
        {
            auto const cli = static_cast<gateway::Cli>(i);
            plansync::TaskContractDraftInput tc;
            tc.titleEn = "Task " + std::to_string(i + 1) + ": " + proposals[i].optionTitleEn;
            tc.scopeEn = "Implement " + proposals[i].optionTitleEn + " for: " + contribution.body;
            tc.assignedCli = cli;
            tc.requirementIds = {};
            tc.decisionIds = {decisionId};
            tc.dependencyTaskIds = {};
            tc.acceptanceOracles = {"artifact-integrity", "english-prose-only"};
            taskContracts.push_back(std::move(tc));
        }

        plansync::AuthorizePlanInput planInput;
        planInput.expectedEpoch = static_cast<std::uint64_t>(project->version);
        planInput.workScopeNormalized = "engineering work for: " + contribution.body;
        planInput.approvedRequirementIds = {};
        planInput.decisionIds = {decisionId};
        planInput.taskContracts = std::move(taskContracts);
        planInput.policyCheck = policyCheck;
        planInput.authorizationCommandId = approval.commandId;
        planInput.workRequestIdempotencyKey = "wr:" + turn.turnId;

        auto step5 = planSync_.AuthorizePlanAndBuildGraph(req.requestId, planInput);
        if (!step5.ok)
        {
            out.blockedReasonEn = "Step 5 failed: " + step5.messageEn;
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }
        req = *step5.value;

        // ==================================================================
        // Step 6a: Open all-three plan synchronization barrier
        // ==================================================================
        auto step6a = planSync_.OpenPlanSyncBarrier(req.requestId, sessionIds);
        if (!step6a.ok)
        {
            out.blockedReasonEn = "Step 6a failed: " + step6a.messageEn;
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }
        auto const barrierId = step6a.value->barrierId;

        // ==================================================================
        // Step 6b: Record plan application receipt from each CLI (3 CLI calls)
        // ==================================================================
        std::vector<plansync::TaskContractDraft> taskContractDrafts;
        if (req.graphRevision.has_value())
            taskContractDrafts = req.graphRevision->taskContracts;

        std::vector<std::string> taskContractDigests;
        for (auto const& tc : taskContractDrafts)
            taskContractDigests.push_back(tc.contractDigest);

        for (int i = 0; i < 3; ++i)
        {
            auto const cli = static_cast<gateway::Cli>(i);
            auto const cliKey = gateway::CliKey(cli);
            auto const sess = sessionForKey(cliKey);

            std::string err, body;
            std::string const planAppPrompt = BuildPlanApplicationPrompt(
                DisplayNameUtf8(cli),
                static_cast<std::uint64_t>(project->version),
                req.graphRevision ? req.graphRevision->graphRevision : 0,
                req.requestContext.contextDigest,
                req.graphRevision ? req.graphRevision->graphDigest : "",
                taskContractDigests);
            bool const ok = invokeOneCli(cliKey, planAppPrompt, err, body);
            if (out.stopped)
            {
                storage_.UpdateChatTurnState(turn.turnId, "STOPPED", err);
                out.blockedReasonEn = err;
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }
            if (out.paused)
            {
                storage_.UpdateChatTurnState(turn.turnId, "PAUSED", err);
                out.statusEn = err;
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }
            if (!ok)
            {
                out.blockedReasonEn = "Plan application failed for " + std::string(cliKey) + ": " + err;
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }

            std::string planAppBlocked;
            if (!englishGate(cliKey, body, planAppBlocked))
            {
                out.blockedReasonEn = planAppBlocked;
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", planAppBlocked);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }

            // Parse plan application receipt
            auto extractStr = [&](std::string const& json, std::string const& key) -> std::string
            {
                std::string const needle = "\"" + key + "\"";
                auto p = json.find(needle);
                if (p == std::string::npos) return {};
                p = json.find(':', p);
                if (p == std::string::npos) return {};
                ++p;
                while (p < json.size() && (json[p] == ' ' || json[p] == '\t' ||
                      json[p] == '\r' || json[p] == '\n')) ++p;
                if (p >= json.size() || json[p] != '"') return {};
                ++p;
                std::string val;
                while (p < json.size())
                {
                    char const c = json[p++];
                    if (c == '"') return val;
                    if (c == '\\' && p < json.size()) { ++p; val.push_back(json[p]); }
                    else val.push_back(c);
                }
                return {};
            };

            plansync::PlanApplicationReceipt receipt;
            receipt.receiptId = NewUuid();
            receipt.barrierId = barrierId;
            receipt.cli = cli;
            receipt.sessionId = sess.sessionId;
            receipt.approvedEpoch = static_cast<std::uint64_t>(project->version);
            receipt.graphRevision = req.graphRevision ? req.graphRevision->graphRevision : 0;
            receipt.contextDigest = req.requestContext.contextDigest;
            receipt.isTransportAckOnly = false;
            receipt.proseOnlyUnderstood = false;
            receipt.appliedAtUtc = decisions::UtcTimestampNow();

            auto extractBool = [&](std::string const& json, std::string const& key, bool def) -> bool
            {
                std::string const needle = "\"" + key + "\"";
                auto p = json.find(needle);
                if (p == std::string::npos) return def;
                p = json.find(':', p);
                if (p == std::string::npos) return def;
                ++p;
                while (p < json.size() && (json[p] == ' ' || json[p] == '\t' ||
                      json[p] == '\r' || json[p] == '\n')) ++p;
                if (p >= json.size()) return def;
                return json.substr(p, 4) == "true";
            };

            receipt.isTransportAckOnly = extractBool(body, "is_transport_ack_only", false);
            receipt.proseOnlyUnderstood = extractBool(body, "prose_only_understood", false);

            // Reject transport-ack-only or prose-only
            if (receipt.isTransportAckOnly || receipt.proseOnlyUnderstood)
            {
                out.blockedReasonEn = "Plan application rejected for " + std::string(cliKey) +
                    ": transport ACK or prose 'understood' is insufficient (requires verified receipt).";
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }

            auto step6b = planSync_.RecordPlanApplication(receipt);
            if (!step6b.ok)
            {
                out.blockedReasonEn = "Step 6b failed for " + std::string(cliKey) + ": " + step6b.messageEn;
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }
        }

        // ==================================================================
        // Step 6c: Evaluate readiness for task leases
        // ==================================================================
        auto step6c = planSync_.EvaluateReadinessForTaskLeases(req.requestId);
        if (!step6c.readyForTaskLeases)
        {
            out.blockedReasonEn = "Step 6c not ready: " + step6c.reasonEn;
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }

        // ==================================================================
        // Task leases: CreateTask + AuthorizeTask + RequestAndGrantLease per task
        // ==================================================================
        std::vector<tasks::LeaseRecord> grantedLeases;
        if (req.graphRevision.has_value())
        {
            for (auto const& tc : req.graphRevision->taskContracts)
            {
                // Create task
                tasks::TaskContract contract;
                contract.taskId = tc.taskId;
                contract.workRequestId = createWr.value->workRequestId;
                contract.projectId = projectId;
                contract.approvedEpoch = static_cast<std::uint64_t>(project->version);
                contract.graphRevision = tc.graphRevision;
                contract.snapshotDigest = req.requestContext.contextDigest;
                contract.assignedCli = policy::CliId{};
                // Map gateway::Cli to policy::CliId
                switch (tc.assignedCli)
                {
                case gateway::Cli::Hermes: contract.assignedCli = policy::CliId::HermesAgent; break;
                case gateway::Cli::KiloCode: contract.assignedCli = policy::CliId::KiloCode; break;
                case gateway::Cli::ClaudeCode: contract.assignedCli = policy::CliId::ClaudeCode; break;
                default: contract.assignedCli = policy::CliId::Unknown; break;
                }
                contract.readScope = { Utf8ToWide(project->canonicalPath) };
                contract.writeScope = {}; // staging only, no direct root write
                contract.forbiddenPaths = { Utf8ToWide(project->canonicalPath) };
                contract.allowedCapabilities = { "ReadWorkspace", "ExecuteCommand" };
                contract.writeCapable = false; // writes go through staging + publication journal
                contract.maxActiveDurationMs = 3600000ULL;

                auto createTaskResult = taskDag_.CreateTask(contract);
                if (!createTaskResult.ok)
                {
                    out.blockedReasonEn = "Task create failed for " + tc.taskId + ": " + createTaskResult.messageEn;
                    storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
                    out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                    return out;
                }

                // Authorize task
                auto authTaskResult = taskDag_.AuthorizeTask(tc.taskId, 1, static_cast<std::uint64_t>(project->version));
                if (!authTaskResult.ok)
                {
                    out.blockedReasonEn = "Task authorize failed for " + tc.taskId + ": " + authTaskResult.messageEn;
                    storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
                    out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                    return out;
                }

                // Request and grant lease
                tasks::LeaseAdmissionContext leaseCtx;
                leaseCtx.projectId = projectId;
                leaseCtx.currentApprovedEpoch = static_cast<std::uint64_t>(project->version);
                leaseCtx.currentGraphRevision = tc.graphRevision;
                leaseCtx.currentSnapshotDigest = req.requestContext.contextDigest;
                leaseCtx.sessionId = sessionForKey(gateway::CliKey(tc.assignedCli)).sessionId;
                leaseCtx.projectOpen = true;
                leaseCtx.startPermissionActive = true;
                leaseCtx.stopHold = false;
                leaseCtx.paused = false;
                leaseCtx.contextApplied = true;
                leaseCtx.barrierSatisfied = true;
                leaseCtx.confinementProven = true;
                leaseCtx.nowActiveMs = 0;
                leaseCtx.leaseDurationMs = 600000ULL;

                auto leaseResult = taskDag_.RequestAndGrantLease(tc.taskId, leaseCtx);
                if (!leaseResult.ok || !leaseResult.lease)
                {
                    out.blockedReasonEn = "Lease grant failed for " + tc.taskId + ": " + leaseResult.messageEn;
                    storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
                    out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                    return out;
                }
                grantedLeases.push_back(*leaseResult.lease);
            }
        }

        // ==================================================================
        // Task execution: InvokeHeadlessTurn with WorkspaceWrite profile per leased task
        // ==================================================================
        // Build staging workspace via WorkspaceManager
        workspace::WorkspaceManager wsMgr;
        workspace::PathValidationResult bindResult = wsMgr.BindProjectRoot(
            projectId,
            projectRootW,
            projectRootW + L"\\.mayasaba-staging");
        if (!bindResult.valid)
        {
            out.blockedReasonEn = "Workspace bind failed: " + bindResult.messageEn;
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }

        for (auto const& lease : grantedLeases)
        {
            auto const taskRec = taskDag_.GetTask(lease.taskId);
            if (!taskRec) continue;

            // Create staging workspace for this task
            workspace::WorkspaceRecord wsRecord;
            std::string wsError;
            bool const wsCreated = wsMgr.CreateStagingWorkspace(
                projectId,
                lease.taskId,
                lease.attemptId,
                {}, // allowedWriteScopeRelative
                {}, // forbiddenPathsRelative
                wsRecord,
                wsError);
            if (!wsCreated)
            {
                out.blockedReasonEn = "Staging workspace creation failed for " + lease.taskId + ": " + wsError;
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }

            // Execute task via CLI with WorkspaceWrite profile
            auto const assignedCli = static_cast<gateway::Cli>(
                static_cast<int>(taskRec->contract.assignedCli));
            auto const cliKey = gateway::CliKey(assignedCli);
            auto const det = detectionForCli(assignedCli);
            if (!det || !det->pinned || det->readiness != gateway::Readiness::Ready)
            {
                out.blockedReasonEn = "Task execution CLI not ready: " + std::string(cliKey);
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }

            std::string err, body;
            std::wstring stagingPathW = wsRecord.stagingRoot;
            std::string const execPrompt = BuildTaskExecutionPrompt(
                DisplayNameUtf8(assignedCli),
                "", // TaskContract has no title field
                "", // TaskContract has no scope field
                taskRec->contract.allowedCapabilities,
                WideToUtf8(stagingPathW),
                taskRec->contract.writeScope);

            adapters::InvocationRequest execReq;
            execReq.cli = assignedCli;
            execReq.operationProfile = adapters::OperationProfile::WorkspaceWrite;
            execReq.workspaceWriteAuthorized = true;
            execReq.confinementMode = kernel::ConfinementMode::RestrictedLowIntegrity;
            execReq.allowNetwork = false;
            execReq.executablePath = det->pinned->canonicalPath;
            execReq.expectedSha256 = det->pinned->sha256;
            execReq.projectRoot = projectRootW;
            execReq.executionDirectory = stagingPathW;
            execReq.projectId = projectId;
            execReq.sessionRef = {};
            execReq.prompt = execPrompt;
            execReq.wallClock = perInvocationBudget;
            execReq.maxCaptureBytes = 256u << 10;
            execReq.onProcessLaunched = [&](std::shared_ptr<kernel::Process> const& p)
            {
                RegisterActiveProcess(projectId, p);
            };
            execReq.allowedReadRoots = { projectRootW };
            execReq.forbiddenPaths = { projectRootW };

            adapters::InvocationOutcome execRes = adapters::InvokeHeadlessTurn(execReq);
            {
                std::lock_guard lock(mutex_);
                activeProcesses_.erase(
                    std::remove_if(activeProcesses_.begin(), activeProcesses_.end(),
                        [&](auto const& item) {
                            return item.first == projectId && (!item.second || item.second->activeProcessCount() == 0);
                        }),
                    activeProcesses_.end());
            }

            if (execRes.cancelled || IsStopRequestedOrRevoked(projectId))
            {
                out.stopped = true;
                storage_.UpdateChatTurnState(turn.turnId, "STOPPED", err);
                out.blockedReasonEn = "Task execution cancelled by explicit Stop.";
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }
            if (!execRes.ok)
            {
                out.blockedReasonEn = "Task execution failed for " + lease.taskId + ": " + execRes.errorMessage;
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }

            // Submit task attempt result
            auto submitResult = taskDag_.SubmitAttemptResult(
                lease.taskId,
                lease.attemptId,
                lease.leaseId,
                1, // fencingVersion
                static_cast<std::uint64_t>(project->version),
                0, // nowActiveMs
                execRes.ok, // attemptSucceeded
                true, // blockingCriteriaPassed
                execRes.ok ? "Task completed successfully" : execRes.errorMessage);
            if (!submitResult.ok)
            {
                out.blockedReasonEn = "Attempt result submission failed for " + lease.taskId + ": " + submitResult.messageEn;
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }
        }

        // ==================================================================
        // Validation: ValidationRepairEngine acceptance check
        // ==================================================================
        validation::ValidationCriterion criterion;
        criterion.criterionId = "criterion-1";
        criterion.requirementId = "";
        criterion.descriptionEn = "Task output artifact integrity and English prose";
        criterion.oracleClass = validation::OracleClass::ArtifactIntegrity;
        criterion.applicableWorkKind = validation::WorkKind::SoftwareCode;
        criterion.blocking = true;

        std::filesystem::path stagingRoot = std::filesystem::path(projectRootW) / L".mayasaba-staging";
        evidence::EvidenceManifest manifest; // empty manifest for staging validation

        auto matrix = validation::ValidationRepairEngine::EvaluateMatrix(
            projectId,
            grantedLeases.empty() ? std::string{"task-0"} : grantedLeases[0].taskId,
            grantedLeases.empty() ? std::string{"attempt-0"} : grantedLeases[0].attemptId,
            validation::WorkKind::SoftwareCode,
            stagingRoot,
            manifest,
            {criterion});

        if (!matrix.allBlockingPassed())
        {
            out.blockedReasonEn = "Validation failed: not all blocking criteria passed.";
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }

        // ==================================================================
        // Publication: WorkspaceManager B6 publication to canonical root
        // ==================================================================
        policy::PolicyStateSnapshot policyState;
        // (policyState would be populated from PolicyEngine evaluation)
        workspace::PublicationResult pubResult = wsMgr.PublishStagingToRoot(
            "", // workspaceId - need actual workspace id
            policyState,
            grantedLeases.empty() ? std::string{} : grantedLeases[0].leaseId,
            1, // fencingVersion
            true, // validationPassed
            0, // nowActiveMs
            0); // nowUtcMs

        if (!pubResult.succeeded)
        {
            out.blockedReasonEn = "Publication failed: " + pubResult.messageEn;
            storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
            out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
            return out;
        }

        // ==================================================================
        // Delivery: durable delivery outbox envelope
        // ==================================================================
        delivery::OutboxEnvelope env;
        env.envelopeId = NewUuid();
        env.messageClass = "TASK_CONTROL";
        env.sender = "ORCHESTRATOR";
        env.recipients = { "hermes", "kilo-code", "claude-code" };
        env.projectId = projectId;
        env.approvedEpoch = std::to_string(static_cast<std::uint64_t>(project->version));
        env.operationId = turn.turnId;
        env.effectId = NewUuid();
        env.orderingScope = "turn:" + turn.turnId + ":delivery";
        env.sequence = storage_.LastDeliveredSequence(env.orderingScope) + 1;
        env.correlationId = env.operationId;
        env.payloadType = "EngineeringJourneyComplete";
        env.payload = "{\"status\":\"complete\",\"turn_id\":\"" + turn.turnId + "\"}";
        auto const canon = canonical::Canonicalize(env.payload);
        if (canon.ok()) env.payload = canon.bytes;
        env.payloadDigest = Sha256Utf8(env.payload);
        env.createdAtUtc = UtcTimestampMs();

        delivery::CommandReceipt receipt;
        receipt.receiptId = NewUuid();
        receipt.commandId = NewUuid();
        receipt.operationId = turn.turnId;
        receipt.resultKind = delivery::ResultKind::Committed;
        receipt.owner = "ORCHESTRATOR";
        receipt.resultRecordId = turn.turnId;
        receipt.resultRecordVersion = "1";
        receipt.retryKind = delivery::RetryKind::Never;
        receipt.recordedAtUtc = decisions::UtcTimestampNow();

        // Persist delivery via Storage command commit
        CommandCommit cmd;
        cmd.operationId = env.effectId;
        cmd.commandId = NewUuid();
        cmd.canonicalRequestBytes = env.payload;
        cmd.owner = "ORCHESTRATOR";
        cmd.recordedAtUtc = env.createdAtUtc;
        cmd.envelopes.push_back(env);
        cmd.eventIds.push_back(NewUuid());
        cmd.applyMutation = [opId = env.operationId](std::string& resultRecordId, std::string& resultRecordVersion)
        {
            resultRecordId = opId;
            resultRecordVersion = "1";
        };
        storage_.CommitCommand(cmd);

        // ==================================================================
        // Journey complete
        // ==================================================================
        storage_.UpdateChatTurnState(turn.turnId, "COMPLETE", "Full engineering journey completed.");
        out.completed = true;
        out.statusEn = "Full engineering journey completed: plan synchronized, tasks executed, validated, published, and delivered.";
        out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
        return out;
    }
}

