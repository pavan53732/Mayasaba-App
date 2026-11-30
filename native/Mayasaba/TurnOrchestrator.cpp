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
    }

    TurnOrchestrator::TurnOrchestrator(Storage& storage)
        : storage_(storage)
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

    std::size_t TurnOrchestrator::ReconcileOnLaunch()
    {
        {
            std::lock_guard lock(mutex_);
            startedProjects_.clear();
        }
        return storage_.ReconcileSessionsOnLaunch();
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

            auto const admission = adapters::VerifySessionAdmissionAndConfinement(
                cli, det->pinned->canonicalPath, det->pinned->sha256, projectRootW, projectRootW);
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
        }
        out.ok = true;
        out.summaryEn = "Started: all three project-scoped CLI sessions (Hermes Agent CLI, Kilo Code CLI, Claude Code CLI) admitted and IDLE.";
        return out;
    }

    StopOutcome TurnOrchestrator::ExplicitStop(std::string const& projectId)
    {
        StopOutcome out;
        std::vector<std::shared_ptr<kernel::Process>> toCancel;
        {
            std::lock_guard lock(mutex_);
            startedProjects_.erase(projectId);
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
                    t.state == "REVIEWING" || t.state == "REVISING")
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

    ChatTurnRecord TurnOrchestrator::EnsureTurnAllocated(
        std::string const& projectId,
        Contribution const& contribution)
    {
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

        // Revalidate durable sessions & stopHold
        auto sessions = storage_.LoadAgentSessions(projectId);
        if (sessions.size() != 3)
        {
            out.waitingForStart = true;
            out.statusEn = "Three project-scoped CLI sessions have not been started yet.";
            return out;
        }
        for (auto const& s : sessions)
        {
            if (s.stopHold)
            {
                out.waitingForStart = true;
                out.statusEn = "Project sessions are held by Stop until next Start.";
                return out;
            }
            if (s.state != "IDLE" && s.state != "BUSY")
            {
                out.blockedReasonEn = DisplayNameUtf8(CliFromKey(s.cliKey)) + " session is " + s.state +
                    (s.lastError.empty() ? "" : (": " + s.lastError));
                storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", out.blockedReasonEn);
                out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                return out;
            }
        }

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

        // Helper to run one headless CLI prompt under Start/Stop/confinement gates
        auto invokeOneCli = [&](std::string const& cliKey, std::string const& promptText,
                                std::string& outError, std::string& outBody) -> bool
        {
            if (IsStopRequestedOrRevoked(projectId))
            {
                out.stopped = true;
                outError = "Cancelled by explicit Stop.";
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

            sess.state = "IDLE";
            sess.lastError.clear();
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
                    if (out.stopped) storage_.UpdateChatTurnState(turn.turnId, "STOPPED", err, rev);
                    else storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", err, rev);
                    out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                    out.blockedReasonEn = err;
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
                    if (out.stopped) storage_.UpdateChatTurnState(turn.turnId, "STOPPED", err, rev);
                    else storage_.UpdateChatTurnState(turn.turnId, "BLOCKED", err, rev);
                    out.turn = *storage_.LoadChatTurnBySubmission(contribution.submissionId);
                    out.blockedReasonEn = err;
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
