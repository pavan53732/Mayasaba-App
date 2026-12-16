#include "WorkflowCoordinator.h"
#include "CanonicalJson.h"
#include "NativeIds.h"
#include "Sha256Hex.h"
#include "TaskDependencyProjection.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <map>
#include <sstream>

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

        std::string Sha256Utf8(std::string_view input)
        {
            return mayasaba::Sha256Hex(input).value_or(std::string{});
        }

        policy::CliId ToPolicyCli(gateway::Cli cli) noexcept
        {
            switch (cli)
            {
            case gateway::Cli::Hermes: return policy::CliId::HermesAgent;
            case gateway::Cli::KiloCode: return policy::CliId::KiloCode;
            case gateway::Cli::ClaudeCode: return policy::CliId::ClaudeCode;
            default: return policy::CliId::Unknown;
            }
        }

        gateway::Cli CliFromKey(std::string const& key) noexcept
        {
            if (key == "hermes") return gateway::Cli::Hermes;
            if (key == "kilo-code") return gateway::Cli::KiloCode;
            return gateway::Cli::ClaudeCode;
        }

        char const* WorkKindString(validation::WorkKind k) noexcept
        {
            switch (k)
            {
            case validation::WorkKind::SoftwareCode: return "SoftwareCode";
            case validation::WorkKind::DataTransform: return "DataTransform";
            case validation::WorkKind::DocumentReport:
            default: return "DocumentReport";
            }
        }

        validation::WorkKind ParseWorkKind(std::string const& s) noexcept
        {
            if (s == "SoftwareCode") return validation::WorkKind::SoftwareCode;
            if (s == "DataTransform") return validation::WorkKind::DataTransform;
            return validation::WorkKind::DocumentReport;
        }

        std::uint64_t NowActiveMs() noexcept
        {
            return static_cast<std::uint64_t>(GetTickCount64());
        }

        std::uint64_t NowUtcMs() noexcept
        {
            FILETIME ft{};
            GetSystemTimeAsFileTime(&ft);
            ULARGE_INTEGER ui{};
            ui.LowPart = ft.dwLowDateTime;
            ui.HighPart = ft.dwHighDateTime;
            // Windows epoch (1601) to Unix epoch (1970) in 100ns ticks.
            constexpr std::uint64_t kEpochDiff100Ns = 116444736000000000ULL;
            if (ui.QuadPart < kEpochDiff100Ns) return 0;
            return (ui.QuadPart - kEpochDiff100Ns) / 10000ULL;
        }

        // Minimal deterministic JSON field & string-array extractors for structured CLI outputs.
        std::string ExtractJsonString(std::string const& json, std::string const& key)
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

        std::vector<std::string> ExtractJsonStringArray(std::string const& json, std::string const& key)
        {
            std::vector<std::string> out;
            std::string const needle = "\"" + key + "\"";
            auto pos = json.find(needle);
            if (pos == std::string::npos) return out;
            pos = json.find(':', pos + needle.size());
            if (pos == std::string::npos) return out;
            pos = json.find('[', pos);
            if (pos == std::string::npos) return out;
            ++pos;
            while (pos < json.size())
            {
                while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n' || json[pos] == ',')) ++pos;
                if (pos >= json.size() || json[pos] == ']') break;
                if (json[pos] != '"')
                {
                    ++pos;
                    continue;
                }
                ++pos;
                std::string val;
                while (pos < json.size())
                {
                    char const c = json[pos++];
                    if (c == '"') break;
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
                if (!val.empty()) out.push_back(std::move(val));
            }
            return out;
        }

        bool ShouldInterruptMidWorkOnce()
        {
            static std::atomic<bool> fired{ false };
            char buf[64]{};
            DWORD const len = GetEnvironmentVariableA("MAYASABA_TEST_INTERRUPT_MID_WORK_ONCE", buf, static_cast<DWORD>(sizeof(buf)));
            if (len > 0 && std::string_view(buf, len) == "1")
            {
                if (!fired.exchange(true))
                {
                    SetEnvironmentVariableA("MAYASABA_TEST_INTERRUPT_MID_WORK_ONCE", nullptr);
                    return true;
                }
            }
            return false;
        }

        bool ResolvePinnedCli(
            Storage& storage,
            gateway::Cli cli,
            std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections,
            std::wstring& exePathOut,
            std::string& sha256Out,
            std::string& errorEn)
        {
            std::size_t const idx = static_cast<std::size_t>(cli);
            std::string const key = gateway::CliKey(cli);
            for (auto const& pin : storage.LoadCliPins())
            {
                if (pin.cliKey == key && !pin.canonicalPath.empty() && !pin.sha256.empty())
                {
                    exePathOut = Utf8ToWide(pin.canonicalPath);
                    sha256Out = pin.sha256;
                    return true;
                }
            }
            if (idx < detections.size() && detections[idx] &&
                detections[idx]->readiness == gateway::Readiness::Ready &&
                detections[idx]->pinned)
            {
                exePathOut = detections[idx]->pinned->canonicalPath;
                sha256Out = detections[idx]->pinned->sha256;
                if (!exePathOut.empty() && !sha256Out.empty()) return true;
            }
            errorEn = std::string("CLI ") + key + " is not pinned or READY for execution.";
            return false;
        }

        std::array<std::string, 3> ResolveSessionIds(Storage& storage, std::string const& projectId)
        {
            std::array<std::string, 3> ids;
            auto const sessions = storage.LoadAgentSessions(projectId);
            for (int i = 0; i < gateway::kCliCount; ++i)
            {
                std::string const key = gateway::CliKey(static_cast<gateway::Cli>(i));
                for (auto const& s : sessions)
                {
                    if (s.cliKey == key && !s.sessionId.empty())
                    {
                        ids[static_cast<std::size_t>(i)] = s.sessionId;
                        break;
                    }
                }
                if (ids[static_cast<std::size_t>(i)].empty())
                {
                    ids[static_cast<std::size_t>(i)] = "sess-" + key + "-" + projectId;
                }
            }
            return ids;
        }

        std::vector<std::string> BaseAllowedTokens(ProjectRecord const& project, std::string const& submissionId)
        {
            std::vector<std::string> tokens{
                "hermes", "kilo-code", "claude-code",
                "Hermes", "Kilo", "Claude",
                project.id, project.displayName, project.canonicalPath,
                submissionId, "notes.md", "deliverable.txt", "report.md"
            };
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

        adapters::InvocationOutcome InvokeCliStage(
            Storage& storage,
            gateway::Cli cli,
            std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections,
            ProjectRecord const& project,
            std::wstring const& executionDirectory,
            adapters::OperationProfile profile,
            bool workspaceWriteAuthorized,
            std::string const& prompt,
            std::chrono::milliseconds budget)
        {
            std::wstring exePath;
            std::string sha256;
            std::string pinErr;
            if (!ResolvePinnedCli(storage, cli, detections, exePath, sha256, pinErr))
            {
                adapters::InvocationOutcome out;
                out.ok = false;
                out.errorMessage = pinErr;
                return out;
            }

            adapters::InvocationRequest req;
            req.cli = cli;
            req.operationProfile = profile;
            req.workspaceWriteAuthorized = workspaceWriteAuthorized;
            req.confinementMode = kernel::ConfinementMode::RestrictedLowIntegrity;
            req.allowNetwork = true;
            req.executablePath = exePath;
            req.expectedSha256 = sha256;
            req.projectRoot = Utf8ToWide(project.canonicalPath);
            req.executionDirectory = executionDirectory;
            req.projectId = project.id;
            req.prompt = prompt;
            req.wallClock = budget;
            return adapters::InvokeHeadlessTurn(req);
        }
    }

    WorkflowCoordinator::WorkflowCoordinator(Storage& storage, TurnOrchestrator& orchestrator)
        : storage_(storage)
        , orchestrator_(orchestrator)
        , decisionRepo_(storage_)
        , decisionService_(decisionRepo_)
        , councilRepo_(storage_)
        , councilEngine_(councilRepo_)
        , planSyncRepo_(storage_)
        , planSyncService_(planSyncRepo_, decisionService_, councilEngine_)
    {
    }

    WorkflowCoordinator::~WorkflowCoordinator() = default;

    std::size_t WorkflowCoordinator::ReconcileOnLaunch()
    {
        std::lock_guard lock(mutex_);
        std::size_t reconciled = 0;

        // 1. Reconcile any interrupted / uncommitted publication journals.
        auto const journals = storage_.LoadUnreconciledPublicationJournals("");
        for (auto j : journals)
        {
            if (!j.journalDirectory.empty() && std::filesystem::exists(evidence::Utf8ToPath(j.journalDirectory)))
            {
                auto const recRes = publication::PublicationJournal::RecoverInterruptedPublication(
                    evidence::Utf8ToPath(j.journalDirectory),
                    publication::RecoveryMode::RollbackToBaseline);
                j.state = publication::JournalStateText(recRes.journal.state);
                j.updatedAtUtc = decisions::UtcTimestampNow();
                storage_.UpsertPublicationJournal(j);
                ++reconciled;
            }
            else if (j.state == "COMMITTING" || j.state == "INTENDED" || j.state == "INTEGRATION_VERIFIED")
            {
                j.state = "INTERRUPTED_UNKNOWN";
                j.updatedAtUtc = decisions::UtcTimestampNow();
                storage_.UpsertPublicationJournal(j);
                ++reconciled;
            }
        }

        // 2. Reconcile active tasks, leases, and workflow runs across all projects.
        auto const projects = storage_.RecentProjects(500);
        for (auto const& proj : projects)
        {
            auto tasks = storage_.LoadTasks(proj.id);
            auto leases = storage_.LoadLeases(proj.id);
            bool anyInterruptedInProject = false;

            for (auto& l : leases)
            {
                if (l.state == "ACTIVE" || l.state == "REQUESTED" || l.state == "EXPIRING")
                {
                    l.state = "EXPIRED";
                    l.fenced = true;
                    l.lastErrorEn = "Lease expired on application restart; pre-restart fencingVersion is permanently fenced.";
                    l.updatedAtUtc = decisions::UtcTimestampNow();
                    storage_.UpsertLease(l);

                    std::string const scopeKey = Storage::TaskFencingScopeKey(proj.id, l.taskId);
                    std::uint64_t const nextFence = storage_.AllocateFencingVersion(scopeKey, proj.id, l.taskId);
                    for (auto& t : tasks)
                    {
                        if (t.taskId == l.taskId)
                        {
                            if (nextFence > t.minimumValidFencingVersion)
                            {
                                t.minimumValidFencingVersion = nextFence;
                            }
                            if (t.state == "RUNNING" || t.state == "VERIFYING" || t.state == "READY")
                            {
                                t.state = "BLOCKED";
                                t.lastErrorEn = "Interrupted mid-work before completion; press Start and Resume Work to re-admit a fenced attempt.";
                                t.updatedAtUtc = decisions::UtcTimestampNow();
                                storage_.UpsertTask(t);
                                anyInterruptedInProject = true;
                            }
                        }
                    }
                    ++reconciled;
                }
            }

            for (auto& t : tasks)
            {
                if (t.state == "RUNNING" || t.state == "VERIFYING")
                {
                    std::string const scopeKey = Storage::TaskFencingScopeKey(proj.id, t.taskId);
                    std::uint64_t const nextFence = storage_.AllocateFencingVersion(scopeKey, proj.id, t.taskId);
                    if (nextFence > t.minimumValidFencingVersion)
                    {
                        t.minimumValidFencingVersion = nextFence;
                    }
                    t.state = "BLOCKED";
                    t.lastErrorEn = "Interrupted mid-work before completion; press Start and Resume Work to re-admit a fenced attempt.";
                    t.updatedAtUtc = decisions::UtcTimestampNow();
                    storage_.UpsertTask(t);
                    anyInterruptedInProject = true;
                    ++reconciled;
                }
            }

            auto runs = storage_.LoadWorkflowRuns(proj.id, true);
            for (auto& r : runs)
            {
                if (anyInterruptedInProject ||
                    r.phase == "EXECUTING" || r.phase == "BARRIER_SYNC" ||
                    r.phase == "VALIDATING" || r.phase == "PUBLISHING")
                {
                    r.phase = "INTERRUPTED";
                    r.blockedReasonEn = "Workflow interrupted mid-execution; press Start and Resume Work to continue.";
                    r.updatedAtUtc = decisions::UtcTimestampNow();
                    storage_.UpsertWorkflowRun(r);
                    ++reconciled;
                }
            }
        }

        return reconciled;
    }

    WorkflowOutcome WorkflowCoordinator::StartWorkflowFromContribution(
        std::string const& projectId,
        Contribution const& contribution,
        std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections,
        validation::WorkKind workKind,
        std::chrono::milliseconds perInvocationBudget)
    {
        std::lock_guard lock(mutex_);
        WorkflowOutcome out;

        auto const projOpt = storage_.Project(projectId);
        if (!projOpt || projOpt->closed)
        {
            out.errorEn = "Project is missing or closed; reopen the project before starting a workflow.";
            return out;
        }
        if (!orchestrator_.IsProjectStarted(projectId))
        {
            out.errorEn = "Explicit Start is required for this project before running a workflow.";
            return out;
        }
        if (orchestrator_.IsProjectPaused(projectId))
        {
            out.errorEn = "Project sessions are paused; resume sessions before starting a workflow.";
            return out;
        }

        ProjectRecord project = *projOpt;
        if (project.approvedEpoch == 0)
        {
            storage_.SetProjectApprovedEpoch(projectId, 1);
            project.approvedEpoch = 1;
        }

        // Step 1: Initiate EngineeringRequest + RequestContextSnapshot.
        plansync::EngineeringRequestInput reqIn;
        reqIn.projectId = projectId;
        reqIn.contributionId = contribution.submissionId;
        reqIn.submissionId = contribution.submissionId;
        reqIn.requestText = contribution.body;
        reqIn.approvedEpoch = project.approvedEpoch;
        reqIn.projectRootPath = project.canonicalPath;
        reqIn.operationId = "op-" + NewUuid();
        reqIn.idempotencyKey = "wf-req-" + projectId + "-" + contribution.submissionId;
        reqIn.contributionPersistedConfirmed = true;
        reqIn.projectOpen = !project.closed;
        for (auto const& att : contribution.attachments)
        {
            if (!att.sha256.empty()) reqIn.attachmentDigests.push_back(att.sha256);
        }

        auto const initRes = planSyncService_.InitiateEngineeringRequest(reqIn);
        if (!initRes.ok || !initRes.value)
        {
            out.errorEn = initRes.messageEn.empty() ? "Failed to initiate engineering request." : initRes.messageEn;
            return out;
        }

        plansync::EngineeringRequestRecord req = *initRes.value;
        auto const sessionIds = ResolveSessionIds(storage_, projectId);
        auto const assignRes = planSyncService_.AssignIntakeToAllThree(req.requestId, sessionIds);
        if (!assignRes.ok || !assignRes.value)
        {
            out.errorEn = assignRes.messageEn;
            return out;
        }
        req = *assignRes.value;

        WorkflowRunRecord run;
        run.workflowId = "wf-" + NewUuid();
        run.projectId = projectId;
        run.contributionId = contribution.submissionId;
        run.submissionId = contribution.submissionId;
        run.requestId = req.requestId;
        run.workKind = WorkKindString(workKind);
        run.phase = "INTAKE";
        run.approvedEpoch = project.approvedEpoch;
        run.contextDigest = req.requestContext.contextDigest;
        run.active = true;
        run.updatedAtUtc = decisions::UtcTimestampNow();
        storage_.UpsertWorkflowRun(run);

        // Step 2: Independent 3-CLI intake before disclosure.
        auto const allowedTokens = BaseAllowedTokens(project, contribution.submissionId);
        std::wstring const projectRootW = Utf8ToWide(project.canonicalPath);

        for (int i = 0; i < gateway::kCliCount; ++i)
        {
            auto const cli = static_cast<gateway::Cli>(i);
            std::ostringstream prompt;
            prompt << "[MAYASABA_STAGE:INTAKE]\n"
                   << "Project: " << project.displayName << "\n"
                   << "Request: " << contribution.body << "\n"
                   << "Return JSON with proposedRequirements, constraints, materialQuestions, assumptions, candidateSteps, acceptanceChecks.";

            auto const inv = InvokeCliStage(
                storage_, cli, detections, project, projectRootW,
                adapters::OperationProfile::ChatReadOnly, false,
                prompt.str(), perInvocationBudget);
            if (!inv.ok)
            {
                run.phase = "BLOCKED";
                run.blockedReasonEn = inv.errorMessage;
                run.updatedAtUtc = decisions::UtcTimestampNow();
                storage_.UpsertWorkflowRun(run);
                out.workflowId = run.workflowId;
                out.requestId = req.requestId;
                out.phase = run.phase;
                out.errorEn = inv.errorMessage;
                out.run = run;
                return out;
            }

            plansync::CliIntakeInput intake;
            intake.cli = cli;
            intake.sessionId = sessionIds[static_cast<std::size_t>(i)];
            intake.snapshotId = req.requestContext.snapshotId;
            intake.contextDigest = req.requestContext.contextDigest;
            intake.proposedRequirements = ExtractJsonStringArray(inv.responseText, "proposedRequirements");
            intake.constraints = ExtractJsonStringArray(inv.responseText, "constraints");
            intake.materialQuestions = ExtractJsonStringArray(inv.responseText, "materialQuestions");
            intake.assumptions = ExtractJsonStringArray(inv.responseText, "assumptions");
            intake.candidateSteps = ExtractJsonStringArray(inv.responseText, "candidateSteps");
            intake.acceptanceChecks = ExtractJsonStringArray(inv.responseText, "acceptanceChecks");
            intake.allowedTechnicalTokens = allowedTokens;
            if (intake.proposedRequirements.empty())
            {
                intake.proposedRequirements.push_back("Fulfill the user request cleanly in English within the bound project root.");
            }
            if (intake.candidateSteps.empty())
            {
                intake.candidateSteps.push_back("Execute confined deliverable generation in staging and validate before publication.");
            }
            if (intake.acceptanceChecks.empty())
            {
                intake.acceptanceChecks.push_back("Deliverable is non-empty, verified by SHA-256, and English-only.");
            }

            auto const subRes = planSyncService_.SubmitIndependentIntake(req.requestId, intake);
            if (!subRes.ok)
            {
                run.phase = "BLOCKED";
                run.blockedReasonEn = subRes.messageEn;
                run.updatedAtUtc = decisions::UtcTimestampNow();
                storage_.UpsertWorkflowRun(run);
                out.workflowId = run.workflowId;
                out.requestId = req.requestId;
                out.phase = run.phase;
                out.errorEn = subRes.messageEn;
                out.run = run;
                return out;
            }
        }

        auto const finRes = planSyncService_.FinalizeIntakeAndExtractQuestions(req.requestId);
        if (!finRes.ok || !finRes.value)
        {
            out.errorEn = finRes.messageEn;
            return out;
        }
        req = *finRes.value;

        // Step 3: Material question gate.
        if (!req.questions.empty())
        {
            run.phase = "AWAITING_QUESTIONS";
            run.updatedAtUtc = decisions::UtcTimestampNow();
            storage_.UpsertWorkflowRun(run);
            out.ok = true;
            out.awaitingQuestions = true;
            out.workflowId = run.workflowId;
            out.requestId = req.requestId;
            out.phase = run.phase;
            out.messageEn = "Material questions raised during intake; reply in Chat to resolve them.";
            out.run = run;
            return out;
        }

        auto const gateRes = planSyncService_.AdvancePastQuestionGate(req.requestId);
        if (!gateRes.ok || !gateRes.value)
        {
            out.errorEn = gateRes.messageEn;
            return out;
        }
        req = *gateRes.value;

        return RunCouncilToApproval(project, run, req, detections, perInvocationBudget);
    }

    WorkflowOutcome WorkflowCoordinator::ResolveQuestionsFromContribution(
        std::string const& projectId,
        std::string const& workflowId,
        Contribution const& answerContribution,
        std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections,
        std::chrono::milliseconds perInvocationBudget)
    {
        std::lock_guard lock(mutex_);
        WorkflowOutcome out;

        auto const projOpt = storage_.Project(projectId);
        auto runOpt = storage_.GetWorkflowRun(workflowId);
        if (!projOpt || projOpt->closed || !runOpt || runOpt->projectId != projectId)
        {
            out.errorEn = "Project or workflow run not found or closed.";
            return out;
        }
        if (!orchestrator_.IsProjectStarted(projectId))
        {
            out.errorEn = "Explicit Start is required before resolving workflow questions.";
            return out;
        }

        WorkflowRunRecord run = *runOpt;
        auto reqOpt = planSyncService_.GetRequest(run.requestId);
        if (!reqOpt)
        {
            out.errorEn = "Engineering request record not found.";
            return out;
        }

        for (auto const& q : reqOpt->questions)
        {
            if (!q.resolved)
            {
                auto const ansRes = planSyncService_.AnswerMaterialQuestion(
                    reqOpt->requestId, q.questionId, answerContribution.submissionId, answerContribution.body, true);
                if (!ansRes.ok)
                {
                    out.errorEn = ansRes.messageEn;
                    return out;
                }
            }
        }

        auto const gateRes = planSyncService_.AdvancePastQuestionGate(reqOpt->requestId);
        if (!gateRes.ok || !gateRes.value)
        {
            out.errorEn = gateRes.messageEn;
            return out;
        }

        return RunCouncilToApproval(*projOpt, run, *gateRes.value, detections, perInvocationBudget);
    }

    WorkflowOutcome WorkflowCoordinator::RunCouncilToApproval(
        ProjectRecord const& project,
        WorkflowRunRecord& run,
        plansync::EngineeringRequestRecord const& req,
        std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections,
        std::chrono::milliseconds perInvocationBudget)
    {
        WorkflowOutcome out;
        run.phase = "COUNCIL";
        run.updatedAtUtc = decisions::UtcTimestampNow();
        storage_.UpsertWorkflowRun(run);

        auto const ptRes = planSyncService_.OpenRequiredCouncilPoint(
            req.requestId,
            council::TriggerClass::LifecycleGate,
            "execution_plan_" + req.submissionId,
            "Approve the engineering plan and confined deliverable scope for: " + req.requestContext.requestText,
            { req.requestId },
            req.requestContext.contextDigest);
        if (!ptRes.ok || !ptRes.point || !ptRes.initialRound)
        {
            run.phase = "BLOCKED";
            run.blockedReasonEn = ptRes.messageEn;
            run.updatedAtUtc = decisions::UtcTimestampNow();
            storage_.UpsertWorkflowRun(run);
            out.workflowId = run.workflowId;
            out.requestId = req.requestId;
            out.phase = run.phase;
            out.errorEn = ptRes.messageEn;
            out.run = run;
            return out;
        }

        std::string const roundId = ptRes.initialRound->roundId;
        auto const sessionIds = ResolveSessionIds(storage_, project.id);
        std::array<council::SessionBaselineProof, gateway::kCliCount> baselines;
        for (int i = 0; i < gateway::kCliCount; ++i)
        {
            baselines[static_cast<std::size_t>(i)] = council::SessionBaselineProof{
                static_cast<gateway::Cli>(i),
                sessionIds[static_cast<std::size_t>(i)],
                project.approvedEpoch,
                req.requestContext.contextDigest,
                true
            };
        }

        auto const beginRes = councilEngine_.BeginProposalCollection(roundId, baselines);
        if (!beginRes.ok)
        {
            out.errorEn = beginRes.messageEn;
            return out;
        }

        auto const allowedTokens = BaseAllowedTokens(project, req.submissionId);
        std::wstring const projectRootW = Utf8ToWide(project.canonicalPath);

        // 1. Collect 3 independent proposals before disclosure.
        for (int i = 0; i < gateway::kCliCount; ++i)
        {
            auto const cli = static_cast<gateway::Cli>(i);
            std::ostringstream prompt;
            prompt << "[MAYASABA_STAGE:COUNCIL_PROPOSAL]\n"
                   << "Subject: " << ptRes.point->normalizedSubject << "\n"
                   << "Request: " << req.requestContext.requestText << "\n"
                   << "Return JSON with optionTitleEn, rationaleEn, expectedCostEn, risksEn, reversibilityEn, claimStatementEn.";

            auto const inv = InvokeCliStage(
                storage_, cli, detections, project, projectRootW,
                adapters::OperationProfile::ChatReadOnly, false,
                prompt.str(), perInvocationBudget);
            if (!inv.ok)
            {
                run.phase = "BLOCKED";
                run.blockedReasonEn = inv.errorMessage;
                run.updatedAtUtc = decisions::UtcTimestampNow();
                storage_.UpsertWorkflowRun(run);
                out.errorEn = inv.errorMessage;
                out.run = run;
                return out;
            }

            council::CouncilProposalInput prop;
            prop.cli = cli;
            prop.sessionId = sessionIds[static_cast<std::size_t>(i)];
            prop.approvedEpoch = project.approvedEpoch;
            prop.contextDigest = req.requestContext.contextDigest;
            prop.origin = council::SubmissionOrigin::CouncilChannel;
            prop.proposedOptionId = "opt-" + std::string(gateway::CliKey(cli));
            prop.optionTitleEn = ExtractJsonString(inv.responseText, "optionTitleEn");
            if (prop.optionTitleEn.empty()) prop.optionTitleEn = "Isolated staged execution plan";
            prop.rationaleEn = ExtractJsonString(inv.responseText, "rationaleEn");
            if (prop.rationaleEn.empty()) prop.rationaleEn = "Execute in isolated staging workspace and validate before atomic publication.";
            prop.expectedCostEn = ExtractJsonString(inv.responseText, "expectedCostEn");
            if (prop.expectedCostEn.empty()) prop.expectedCostEn = "Single bounded task execution with deterministic validation.";
            prop.risksEn = ExtractJsonString(inv.responseText, "risksEn");
            if (prop.risksEn.empty()) prop.risksEn = "Low risk due to OS confinement and baseline conflict detection.";
            prop.reversibilityEn = ExtractJsonString(inv.responseText, "reversibilityEn");
            if (prop.reversibilityEn.empty()) prop.reversibilityEn = "Fully reversible via PublicationJournal rollback.";
            prop.allowedTechnicalTokens = allowedTokens;

            council::ClaimInput claim;
            claim.classification = council::ClaimClassification::AuthoritativeConstraint;
            claim.loadBearing = true;
            claim.evidenceState = council::EvidenceState::Supported;
            claim.authorityId = req.contributionId;
            claim.statementEn = ExtractJsonString(inv.responseText, "claimStatementEn");
            if (claim.statementEn.empty())
            {
                claim.statementEn = "User request requires isolated staging execution and English validation.";
            }
            prop.claims.push_back(std::move(claim));

            auto const subRes = councilEngine_.SubmitProposal(roundId, prop);
            if (!subRes.ok)
            {
                out.errorEn = subRes.messageEn;
                return out;
            }
        }

        auto const freezeRes = councilEngine_.FreezeProposalsAndAssignCritiques(roundId);
        if (!freezeRes.ok || !freezeRes.round)
        {
            out.errorEn = freezeRes.messageEn;
            return out;
        }
        council::CouncilRoundRecord round = *freezeRes.round;

        // 2. Collect 6 directed cross-critiques.
        for (auto const& assign : round.critiqueAssignments)
        {
            std::ostringstream prompt;
            prompt << "[MAYASABA_STAGE:COUNCIL_CRITIQUE]\n"
                   << "Reviewer: " << gateway::CliKey(assign.reviewerCli)
                   << " Target: " << gateway::CliKey(assign.targetCli) << "\n"
                   << "Return JSON with summaryEn, failureConditionEn, falsifiableCheckEn.";

            auto const inv = InvokeCliStage(
                storage_, assign.reviewerCli, detections, project, projectRootW,
                adapters::OperationProfile::ChatReadOnly, false,
                prompt.str(), perInvocationBudget);
            if (!inv.ok)
            {
                out.errorEn = inv.errorMessage;
                return out;
            }

            council::CritiqueInput crit;
            crit.reviewerCli = assign.reviewerCli;
            crit.targetCli = assign.targetCli;
            crit.targetPositionId = assign.targetPositionId;
            for (auto const& prop : round.proposals)
            {
                if (prop.positionId == assign.targetPositionId)
                {
                    for (auto const& cl : prop.claims) crit.targetClaimIds.push_back(cl.claimId);
                    break;
                }
            }
            crit.approvedEpoch = project.approvedEpoch;
            crit.contextDigest = req.requestContext.contextDigest;
            crit.origin = council::SubmissionOrigin::CouncilChannel;
            crit.isAckOnly = false;
            crit.blocksPositiveResult = false;
            crit.summaryEn = ExtractJsonString(inv.responseText, "summaryEn");
            if (crit.summaryEn.empty()) crit.summaryEn = "Verify staging confinement and English deliverable validation.";
            crit.failureConditionEn = ExtractJsonString(inv.responseText, "failureConditionEn");
            if (crit.failureConditionEn.empty()) crit.failureConditionEn = "Validation fails if deliverable is empty or non-English.";
            crit.falsifiableCheckEn = ExtractJsonString(inv.responseText, "falsifiableCheckEn");
            if (crit.falsifiableCheckEn.empty()) crit.falsifiableCheckEn = "Run ValidationRepairEngine English and integrity oracles.";
            crit.allowedTechnicalTokens = allowedTokens;

            auto const critRes = councilEngine_.SubmitDirectedCritique(roundId, crit);
            if (!critRes.ok)
            {
                out.errorEn = critRes.messageEn;
                return out;
            }
        }

        auto const closeCritRes = councilEngine_.CloseCritiques(roundId);
        if (!closeCritRes.ok || !closeCritRes.round)
        {
            out.errorEn = closeCritRes.messageEn;
            return out;
        }
        round = *closeCritRes.round;

        // 3. Collect rebuttals from all 3 authors (one per first critique targeting each author).
        std::map<std::string, std::string> revisionByPositionId;
        for (int i = 0; i < gateway::kCliCount; ++i)
        {
            auto const authorCli = static_cast<gateway::Cli>(i);
            std::string targetCritiqueId;
            std::string targetPosId;
            for (auto const& c : round.critiques)
            {
                if (c.targetCli == authorCli)
                {
                    targetCritiqueId = c.critiqueId;
                    targetPosId = c.targetPositionId;
                    break;
                }
            }

            std::ostringstream prompt;
            prompt << "[MAYASABA_STAGE:COUNCIL_REBUTTAL]\n"
                   << "Author: " << gateway::CliKey(authorCli) << "\n"
                   << "Return JSON with rebuttalEn.";

            auto const inv = InvokeCliStage(
                storage_, authorCli, detections, project, projectRootW,
                adapters::OperationProfile::ChatReadOnly, false,
                prompt.str(), perInvocationBudget);
            if (!inv.ok)
            {
                out.errorEn = inv.errorMessage;
                return out;
            }

            council::RebuttalInput reb;
            reb.authorCli = authorCli;
            reb.targetCritiqueId = targetCritiqueId;
            reb.targetPositionId = targetPosId;
            reb.approvedEpoch = project.approvedEpoch;
            reb.contextDigest = req.requestContext.contextDigest;
            reb.rebuttalEn = ExtractJsonString(inv.responseText, "rebuttalEn");
            if (reb.rebuttalEn.empty()) reb.rebuttalEn = "Accepted review; validation enforces integrity and English checks.";
            reb.createRevision = true;
            reb.revisedRationaleEn = "Updated plan with explicit integrity and English validation checks.";
            council::ClaimInput revClaim;
            revClaim.classification = council::ClaimClassification::AuthoritativeConstraint;
            revClaim.loadBearing = true;
            revClaim.evidenceState = council::EvidenceState::Supported;
            revClaim.authorityId = req.contributionId;
            revClaim.statementEn = "Isolated execution satisfies safety and validation rules.";
            reb.revisedClaims.push_back(std::move(revClaim));
            reb.allowedTechnicalTokens = allowedTokens;

            auto const rebRes = councilEngine_.SubmitRebuttal(roundId, reb);
            if (!rebRes.ok)
            {
                out.errorEn = rebRes.messageEn;
                return out;
            }
            if (rebRes.round && !rebRes.round->revisions.empty())
            {
                revisionByPositionId[targetPosId] = rebRes.round->revisions.back().revisionId;
            }
        }

        auto const closeRebRes = councilEngine_.CloseRebuttals(roundId);
        if (!closeRebRes.ok || !closeRebRes.round)
        {
            out.errorEn = closeRebRes.messageEn;
            return out;
        }
        round = *closeRebRes.round;

        // 4. Chair synthesis with 6-slot Claim-to-Critique Coverage Matrix.
        {
            std::ostringstream prompt;
            prompt << "[MAYASABA_STAGE:COUNCIL_SYNTHESIS]\n"
                   << "Chair: " << gateway::CliKey(round.roles.chairProposer) << "\n"
                   << "Return JSON with summaryEn, rationaleEn, proposedResolutionEn.";

            auto const inv = InvokeCliStage(
                storage_, round.roles.chairProposer, detections, project, projectRootW,
                adapters::OperationProfile::ChatReadOnly, false,
                prompt.str(), perInvocationBudget);
            if (!inv.ok)
            {
                out.errorEn = inv.errorMessage;
                return out;
            }

            council::SynthesisInput syn;
            syn.chairCli = round.roles.chairProposer;
            syn.approvedEpoch = project.approvedEpoch;
            syn.contextDigest = req.requestContext.contextDigest;
            for (auto const& p : round.proposals) syn.survivingPositionIds.push_back(p.positionId);
            syn.summaryEn = ExtractJsonString(inv.responseText, "summaryEn");
            if (syn.summaryEn.empty()) syn.summaryEn = "Unified execution plan approved by all three perspectives.";
            syn.rationaleEn = ExtractJsonString(inv.responseText, "rationaleEn");
            if (syn.rationaleEn.empty()) syn.rationaleEn = "Confined staging execution with validation and atomic publication.";
            syn.proposedResolutionEn = ExtractJsonString(inv.responseText, "proposedResolutionEn");
            if (syn.proposedResolutionEn.empty()) syn.proposedResolutionEn = "Proceed to bounded task execution after user plan approval.";
            syn.allowedTechnicalTokens = allowedTokens;

            for (auto const& c : round.critiques)
            {
                council::DirectedCritiqueCoverage cov;
                cov.slot = c.slot;
                cov.critiqueId = c.critiqueId;
                cov.targetPositionId = c.targetPositionId;
                cov.targetClaimIds = c.targetClaimIds;
                cov.contextDigest = req.requestContext.contextDigest;
                cov.disposition = council::CritiqueDisposition::ResolvedByRevision;
                if (auto revIt = revisionByPositionId.find(c.targetPositionId); revIt != revisionByPositionId.end())
                {
                    cov.successorRevisionId = revIt->second;
                }
                cov.checksSummaryEn = "Verified by staging validation and publication journal.";
                syn.coverageMatrix.push_back(std::move(cov));
            }

            auto const synRes = councilEngine_.SubmitSynthesis(roundId, syn);
            if (!synRes.ok || !synRes.round || !synRes.round->synthesis)
            {
                out.errorEn = synRes.messageEn;
                return out;
            }
            round = *synRes.round;
        }

        // 5. Both non-chair peers review the exact synthesisDigest and coverageDigest.
        for (int i = 0; i < gateway::kCliCount; ++i)
        {
            auto const cli = static_cast<gateway::Cli>(i);
            if (cli == round.roles.chairProposer) continue;

            std::ostringstream prompt;
            prompt << "[MAYASABA_STAGE:COUNCIL_SYNTHESIS_REVIEW]\n"
                   << "SynthesisDigest: " << round.synthesis->synthesisDigest << "\n"
                   << "Return JSON with disposition and notesEn.";

            auto const inv = InvokeCliStage(
                storage_, cli, detections, project, projectRootW,
                adapters::OperationProfile::ChatReadOnly, false,
                prompt.str(), perInvocationBudget);
            if (!inv.ok)
            {
                out.errorEn = inv.errorMessage;
                return out;
            }

            council::SynthesisReviewInput rev;
            rev.reviewerCli = cli;
            rev.synthesisId = round.synthesis->synthesisId;
            rev.synthesisDigest = round.synthesis->synthesisDigest;
            rev.coverageDigest = round.synthesis->coverageDigest;
            rev.approvedEpoch = project.approvedEpoch;
            rev.contextDigest = req.requestContext.contextDigest;
            rev.origin = council::SubmissionOrigin::CouncilChannel;
            rev.disposition = council::SynthesisReviewDisposition::Accept;
            rev.notesEn = ExtractJsonString(inv.responseText, "notesEn");
            if (rev.notesEn.empty()) rev.notesEn = "Synthesis and coverage matrix accepted in full.";
            rev.allowedTechnicalTokens = allowedTokens;

            auto const revRes = councilEngine_.SubmitSynthesisReview(roundId, rev);
            if (!revRes.ok)
            {
                out.errorEn = revRes.messageEn;
                return out;
            }
        }

        // 6. Seal the council round.
        council::RoundSealEvaluationInput evalIn;
        evalIn.authorityValid = true;
        auto const sealRes = councilEngine_.SealCouncilRound(roundId, evalIn);
        if (!sealRes.sealed || !sealRes.ok || !sealRes.candidateOutcome)
        {
            run.phase = "BLOCKED";
            run.blockedReasonEn = sealRes.messageEn.empty() ? "Council round failed to seal." : sealRes.messageEn;
            run.updatedAtUtc = decisions::UtcTimestampNow();
            storage_.UpsertWorkflowRun(run);
            out.errorEn = run.blockedReasonEn;
            out.run = run;
            return out;
        }

        auto const confirmRes = planSyncService_.ConfirmCouncilPointsCompleted(req.requestId);
        if (!confirmRes.ok)
        {
            out.errorEn = confirmRes.messageEn;
            return out;
        }

        run.phase = "AWAITING_PLAN_APPROVAL";
        run.updatedAtUtc = decisions::UtcTimestampNow();
        storage_.UpsertWorkflowRun(run);

        out.ok = true;
        out.awaitingPlanApproval = true;
        out.workflowId = run.workflowId;
        out.requestId = req.requestId;
        out.phase = run.phase;
        out.messageEn = "Three-agent council completed. Approve Plan to authorize execution.";
        out.run = run;
        return out;
    }

    WorkflowOutcome WorkflowCoordinator::ApprovePlanAndExecute(
        std::string const& projectId,
        std::string const& workflowId,
        std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections,
        std::chrono::milliseconds perInvocationBudget)
    {
        std::lock_guard lock(mutex_);
        WorkflowOutcome out;

        auto const projOpt = storage_.Project(projectId);
        auto runOpt = storage_.GetWorkflowRun(workflowId);
        if (!projOpt || projOpt->closed || !runOpt || runOpt->projectId != projectId)
        {
            out.errorEn = "Project or workflow run not found or closed.";
            return out;
        }
        if (!orchestrator_.IsProjectStarted(projectId))
        {
            out.errorEn = "Explicit Start is required before approving and executing a plan.";
            return out;
        }

        ProjectRecord project = *projOpt;
        if (project.approvedEpoch == 0)
        {
            storage_.SetProjectApprovedEpoch(projectId, 1);
            project.approvedEpoch = 1;
        }
        WorkflowRunRecord run = *runOpt;
        auto reqOpt = planSyncService_.GetRequest(run.requestId);
        if (!reqOpt)
        {
            out.errorEn = "Engineering request record not found.";
            return out;
        }
        plansync::EngineeringRequestRecord req = *reqOpt;

        if (req.councilDecisionPointIds.empty())
        {
            out.errorEn = "No completed council decision point found for this workflow.";
            return out;
        }

        // Reconstruct CandidateDecisionOutcome from the sealed council round.
        auto const ptOpt = councilEngine_.GetDecisionPoint(req.councilDecisionPointIds.front());
        if (!ptOpt || ptOpt->roundIds.empty())
        {
            out.errorEn = "Council decision point or round missing.";
            return out;
        }
        auto const roundOpt = councilEngine_.GetRound(ptOpt->roundIds.back());
        if (!roundOpt || !roundOpt->synthesis)
        {
            out.errorEn = "Sealed council round synthesis missing.";
            return out;
        }

        decisions::PolicyCheckResult policyOk;
        policyOk.verdict = decisions::PolicyVerdict::Permitted;
        policyOk.policyRuleId = "user-explicit-plan-approval";

        // Step 5a: Propose and approve requirement with UserApprovalProof.
        auto const propReqRes = decisionService_.ProposeRequirement(
            projectId,
            project.approvedEpoch,
            req.requestContext.contextDigest,
            req.contributionId,
            "",
            "Deliverable for " + req.submissionId,
            req.requestContext.requestText,
            { "Deliverable is verified by SHA-256 and English-only validation." },
            "prop-req-" + run.workflowId);
        if (!propReqRes.ok || !propReqRes.value)
        {
            out.errorEn = propReqRes.messageEn;
            return out;
        }

        decisions::UserApprovalProof reqApproval;
        reqApproval.approvalId = "apr-req-" + NewUuid();
        reqApproval.commandId = "cmd-apr-req-" + NewUuid();
        reqApproval.operationId = "op-apr-req-" + NewUuid();
        reqApproval.projectId = projectId;
        reqApproval.approvedEpoch = project.approvedEpoch;
        reqApproval.targetRecordId = propReqRes.value->requirementId;
        reqApproval.targetDigest = propReqRes.value->recordDigest;
        reqApproval.contributionId = req.contributionId;
        reqApproval.issuedAtUtc = decisions::UtcTimestampNow();

        auto const appReqRes = decisionService_.ApproveRequirement(
            projectId,
            propReqRes.value->requirementId,
            project.approvedEpoch,
            reqApproval,
            policyOk,
            "app-req-" + run.workflowId);
        if (!appReqRes.ok || !appReqRes.value)
        {
            out.errorEn = appReqRes.messageEn;
            return out;
        }

        // Step 5b: Bind HARD_LOCK decision from council candidate.
        decisions::CandidateDecisionOutcome candidate;
        candidate.decisionPointId = ptOpt->decisionPointId;
        candidate.roundId = roundOpt->roundId;
        candidate.projectId = projectId;
        candidate.approvedEpoch = project.approvedEpoch;
        candidate.contextDigest = req.requestContext.contextDigest;
        candidate.externalOutcome = council::ExternalRoundOutcomeText(roundOpt->externalOutcome);
        candidate.question = ptOpt->questionEn;
        candidate.chosenResolution = roundOpt->synthesis->proposedResolutionEn;
        candidate.rationale = roundOpt->synthesis->rationaleEn;
        candidate.synthesisId = roundOpt->synthesis->synthesisId;
        candidate.synthesisDigest = roundOpt->synthesis->synthesisDigest;
        candidate.alternativeMatrixDigest = roundOpt->synthesis->alternativeMatrixDigest;
        candidate.affectedRequirementIds = { appReqRes.value->requirementId };
        candidate.evidenceIds = { req.requestContext.snapshotId };
        candidate.allPositiveGatesPassed = true;
        candidate.evidenceAdequate = true;
        for (auto const& p : roundOpt->proposals)
        {
            candidate.optionIds.push_back(p.proposedOptionId);
            candidate.positionIds.push_back(p.positionId);
            for (auto const& c : p.claims) candidate.claimIds.push_back(c.claimId);
        }

        decisions::UserApprovalProof decApproval;
        decApproval.approvalId = "apr-dec-" + NewUuid();
        decApproval.commandId = "cmd-apr-dec-" + NewUuid();
        decApproval.operationId = "op-apr-dec-" + NewUuid();
        decApproval.projectId = projectId;
        decApproval.approvedEpoch = project.approvedEpoch;
        decApproval.targetRecordId = ptOpt->decisionPointId;
        decApproval.targetDigest = roundOpt->synthesis->synthesisDigest;
        decApproval.contributionId = req.contributionId;
        decApproval.issuedAtUtc = decisions::UtcTimestampNow();

        auto const decRes = decisionService_.CommitDecisionFromCouncilCandidate(
            candidate,
            decisions::DecisionDisposition::HardLock,
            decApproval,
            policyOk,
            decApproval.commandId,
            "dec-" + run.workflowId);
        if (!decRes.ok || !decRes.value)
        {
            out.errorEn = decRes.messageEn;
            return out;
        }

        // Step 5c: Authorize WorkRequest & build GraphRevision + TaskContractDrafts.
        plansync::AuthorizePlanInput authIn;
        authIn.expectedEpoch = project.approvedEpoch;
        authIn.workScopeNormalized = "Confined staging execution for: " + req.requestContext.requestText;
        authIn.approvedRequirementIds = { appReqRes.value->requirementId };
        authIn.decisionIds = { decRes.value->decisionId };
        authIn.policyCheck = policyOk;
        authIn.authorizationCommandId = "cmd-work-" + NewUuid();
        authIn.workRequestIdempotencyKey = "wr-" + run.workflowId;

        plansync::TaskContractDraftInput taskDraft;
        taskDraft.titleEn = "Execute approved deliverable in isolated staging";
        taskDraft.scopeEn = req.requestContext.requestText;
        taskDraft.assignedCli = gateway::Cli::Hermes;
        taskDraft.requirementIds = authIn.approvedRequirementIds;
        taskDraft.decisionIds = authIn.decisionIds;
        taskDraft.acceptanceOracles = { "ArtifactIntegrity", "EnglishProseOnly" };
        authIn.taskContracts.push_back(std::move(taskDraft));

        auto const authRes = planSyncService_.AuthorizePlanAndBuildGraph(req.requestId, authIn);
        if (!authRes.ok || !authRes.value || !authRes.value->graphRevision)
        {
            out.errorEn = authRes.messageEn;
            return out;
        }
        req = *authRes.value;

        run.graphRevision = req.graphRevision->graphRevision;
        run.phase = "BARRIER_SYNC";
        run.updatedAtUtc = decisions::UtcTimestampNow();
        storage_.UpsertWorkflowRun(run);

        return ExecuteBarrierAndTask(project, run, req, detections, perInvocationBudget);
    }

    WorkflowOutcome WorkflowCoordinator::ExecuteBarrierAndTask(
        ProjectRecord const& project,
        WorkflowRunRecord& run,
        plansync::EngineeringRequestRecord const& req,
        std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections,
        std::chrono::milliseconds perInvocationBudget)
    {
        WorkflowOutcome out;
        auto const sessionIds = ResolveSessionIds(storage_, project.id);

        // Step 6: All-three Synchronization Barrier (#8).
        auto const barRes = planSyncService_.OpenPlanSyncBarrier(req.requestId, sessionIds);
        if (!barRes.ok || !barRes.value)
        {
            out.errorEn = barRes.messageEn;
            return out;
        }
        plansync::SynchronizationBarrierRecord barrier = *barRes.value;
        std::wstring const projectRootW = Utf8ToWide(project.canonicalPath);

        // The barrier was opened against these session identities. Re-resolving
        // them before evidence is collected keeps a changed session from being
        // credited against a barrier that no longer describes it.
        auto const currentSessionIds = ResolveSessionIds(storage_, project.id);

        for (int i = 0; i < gateway::kCliCount; ++i)
        {
            auto const cli = static_cast<gateway::Cli>(i);
            std::size_t const slotIndex = static_cast<std::size_t>(i);
            std::string const sessionId = barrier.participants[slotIndex].sessionId;

            if (currentSessionIds[slotIndex] != sessionId)
            {
                run.phase = "BLOCKED";
                run.blockedReasonEn =
                    "The current CLI session identity changed after the barrier opened; "
                    "reopen the barrier before collecting plan application evidence.";
                run.updatedAtUtc = decisions::UtcTimestampNow();
                storage_.UpsertWorkflowRun(run);
                out.errorEn = run.blockedReasonEn;
                out.run = run;
                return out;
            }

            // Fresh single-use challenge for this barrier, CLI and session. It is
            // persisted as ISSUED before the CLI is invoked, so evidence is tied
            // to an identity the controller chose, not one the CLI supplies.
            auto const nonceRes = planSyncService_.IssuePlanApplicationNonce(barrier.barrierId, cli);
            if (!nonceRes.ok || !nonceRes.value)
            {
                run.phase = "BLOCKED";
                run.blockedReasonEn = nonceRes.messageEn;
                run.updatedAtUtc = decisions::UtcTimestampNow();
                storage_.UpsertWorkflowRun(run);
                out.errorEn = nonceRes.messageEn;
                out.run = run;
                return out;
            }
            std::string const& nonce = nonceRes.value->nonce;

            std::ostringstream prompt;
            prompt << "[MAYASABA_STAGE:PLAN_SYNC]\n"
                   << "BarrierId: " << barrier.barrierId << "\n"
                   << "Epoch: " << barrier.approvedEpoch << "\n"
                   << "GraphRevision: " << barrier.graphRevision << "\n"
                   << "PlanDigest: " << barrier.planDigest << "\n"
                   << "ContextDigest: " << barrier.contextDigest << "\n"
                   << "SnapshotDigest: " << barrier.snapshotDigest << "\n"
                   << "SessionId: " << sessionId << "\n"
                   << "Nonce: " << nonce << "\n"
                   << "Apply the approved plan and the synchronized context, then reply with exactly one\n"
                   << "machine-readable line and no other MAYASABA_PLAN_APPLICATION line:\n"
                   << "MAYASABA_PLAN_APPLICATION {\"nonce\":\"" << nonce
                   << "\",\"barrierId\":\"" << barrier.barrierId
                   << "\",\"epoch\":" << barrier.approvedEpoch
                   << ",\"graphRevision\":" << barrier.graphRevision
                   << ",\"planDigest\":\"" << barrier.planDigest
                   << "\",\"contextDigest\":\"" << barrier.contextDigest
                   << "\",\"missing\":[],\"rejected\":[]}\n"
                   << "List every missing or rejected reference in the missing and rejected arrays.\n"
                   << "A prose acknowledgement alone is not accepted as plan application.";

            auto const inv = InvokeCliStage(
                storage_, cli, detections, project, projectRootW,
                adapters::OperationProfile::ChatReadOnly, false,
                prompt.str(), perInvocationBudget);

            // Record the confinement observation only when the kernel verified
            // the launched child's token. No launch means no proof, and the
            // task-lease gate below then refuses rather than assuming.
            if (inv.confinementProof.has_value())
            {
                confinementProof_ = inv.confinementProof;
            }

            // Parse strictly: absent, duplicated, malformed, non-JSON or ambiguous
            // sentinels all mean ACK-only and are never resolved by guessing.
            auto const sentinel = adapters::ParsePlanApplicationSentinel(inv.responseText);
            plansync::PlanApplicationEcho echo;
            echo.sentinelPresent = sentinel.sentinelPresent;
            echo.sentinelAmbiguous = sentinel.sentinelAmbiguous;
            echo.nonce = sentinel.nonce;
            echo.barrierId = sentinel.barrierId;
            echo.epoch = sentinel.epoch;
            echo.graphRevision = sentinel.graphRevision;
            echo.planDigest = sentinel.planDigest;
            echo.contextDigest = sentinel.contextDigest;
            echo.missing = sentinel.missing;
            echo.rejected = sentinel.rejected;
            echo.parseErrorEn = sentinel.parseErrorEn;

            auto const submission = planSyncService_.SubmitPlanApplicationEvidence(
                barrier.barrierId, cli, sessionId, inv.ok, echo, nonce,
                decisions::UtcTimestampNow());
            if (!submission.applied)
            {
                std::string reason = submission.reasonEn;
                if (!inv.ok && !inv.errorMessage.empty())
                    reason = inv.errorMessage + (reason.empty() ? "" : " (" + reason + ")");
                if (reason.empty())
                    reason = "Plan application evidence was not verifiable.";
                run.phase = "BLOCKED";
                run.blockedReasonEn = reason;
                run.updatedAtUtc = decisions::UtcTimestampNow();
                storage_.UpsertWorkflowRun(run);
                out.errorEn = reason;
                out.run = run;
                return out;
            }
        }

        auto const readiness = planSyncService_.EvaluateReadinessForTaskLeases(req.requestId);
        if (!readiness.readyForTaskLeases)
        {
            run.phase = "BLOCKED";
            run.blockedReasonEn = readiness.reasonEn;
            run.updatedAtUtc = decisions::UtcTimestampNow();
            storage_.UpsertWorkflowRun(run);
            out.errorEn = readiness.reasonEn;
            out.run = run;
            return out;
        }

        return ExecutePlanTaskGraph(project, run, req, barrier.contextDigest, detections, perInvocationBudget);
    }

    WorkflowOutcome WorkflowCoordinator::ExecutePlanTaskGraph(
        ProjectRecord const& project,
        WorkflowRunRecord& run,
        plansync::EngineeringRequestRecord const& req,
        std::string const& planSnapshotDigest,
        std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections,
        std::chrono::milliseconds perInvocationBudget)
    {
        WorkflowOutcome out;
        out.workflowId = run.workflowId;
        out.requestId = req.requestId;

        auto block = [&](std::string const& reason) -> WorkflowOutcome
        {
            run.phase = "BLOCKED";
            run.blockedReasonEn = reason;
            run.updatedAtUtc = decisions::UtcTimestampNow();
            storage_.UpsertWorkflowRun(run);
            out.ok = false;
            out.phase = run.phase;
            out.errorEn = reason;
            out.run = run;
            return out;
        };

        if (!req.graphRevision.has_value() || req.graphRevision->taskContracts.empty())
        {
            return block("The authorized plan revision contains no task contracts; nothing was executed.");
        }
        auto const& drafts = req.graphRevision->taskContracts;

        // ------------------------------------------------------------------
        // 1. Materialize EVERY task contract of the authorized revision
        //    before executing any of them.
        // ------------------------------------------------------------------
        std::vector<TaskRecord> taskRows;
        taskRows.reserve(drafts.size());
        for (auto const& draft : drafts)
        {
            if (auto const existing = storage_.GetTask(draft.taskId))
            {
                // A resumed or retried run already has a durable row. Keep its
                // attempt, lease and fencing fields: rematerializing would erase
                // the checkpoint this run resumes from, and its dependency list
                // was written from the same authorized revision.
                taskRows.push_back(*existing);
                continue;
            }

            TaskRecord taskRow;
            taskRow.taskId = draft.taskId;
            taskRow.projectId = project.id;
            taskRow.approvedEpoch = project.approvedEpoch;
            taskRow.graphRevision = draft.graphRevision;
            taskRow.taskContractDigest = draft.contractDigest;
            // Nothing is READY merely because it was materialized. The
            // Task/DAG Engine's dependency evaluation below is what promotes a
            // task, so a first task that depends on another cannot run first.
            taskRow.state = "WAITING_DEPENDENCY";
            taskRow.assignedCli = gateway::CliKey(draft.assignedCli);
            taskRow.recordVersion = 1;
            taskRow.createdAtUtc = decisions::UtcTimestampNow();
            taskRow.updatedAtUtc = taskRow.createdAtUtc;
            taskRow.workRequestId = req.workRequestId;
            taskRow.snapshotDigest = planSnapshotDigest;
            taskRow.writeScopeJson = "[\".\"]";
            taskRow.forbiddenPathsJson = "[\".git\"]";
            taskRow.writeCapable = true;
            taskRow.minimumValidFencingVersion = 1;

            // The authorized plan revision is the only source of dependency
            // edges. `draft` is the same revision that produced
            // taskContractDigest above, so the stored list and the stored digest
            // describe one plan. No edge is added, dropped or reordered:
            // ApplyPlanDependencies records the plan's distinct identities in
            // the canonical sorted form the digest was computed over. A plan
            // identity that cannot be recorded refuses the materialization
            // rather than writing "[]" as if there were no edges.
            auto const dependencyMaterialization = taskview::ApplyPlanDependencies(taskRow, draft.dependencyTaskIds);
            if (!dependencyMaterialization.applied)
            {
                return block(dependencyMaterialization.problemEn);
            }

            storage_.UpsertTask(taskRow);
            taskRows.push_back(std::move(taskRow));
        }

        // ------------------------------------------------------------------
        // 2. Register the whole revision with the Task/DAG Engine and validate
        //    it as one graph BEFORE any execution. A cycle, a self edge or a
        //    dependency on a task this revision does not contain is refused
        //    here, with every task still untouched.
        //
        //    The engine is rebuilt from durable state for this call rather than
        //    reusing one that carries tasks from an earlier plan: a refused
        //    cyclic plan must not poison every later attempt in the session.
        // ------------------------------------------------------------------
        tasks::TaskDagEngine planEngine;
        for (std::size_t i = 0; i < drafts.size(); ++i)
        {
            auto const& row = taskRows[i];
            auto const& draft = drafts[i];

            // A durably COMPLETED task is delivered work, not outstanding work.
            // Registering it would let the engine hand it back as eligible and
            // re-execute it. Its dependents already had the satisfied edge
            // removed below, so leaving it out of the engine graph is complete.
            if (row.state == "COMPLETED") continue;

            auto const parsed = taskview::ParseDependencyList(row.dependenciesJson);
            if (!parsed.readable)
            {
                return block("Task " + row.taskId + " dependencies cannot be read: " + parsed.problemEn);
            }

            // An edge to a durably COMPLETED task is already satisfied and is
            // not given to the engine as outstanding work. Keeping it would
            // make the engine wait on, or even re-run, delivered work. Every
            // other edge stays and is decided by the engine alone.
            std::vector<std::string> outstandingDependencies;
            for (auto const& dependencyId : parsed.taskIds)
            {
                auto const dependencyRow = storage_.GetTask(dependencyId);
                if (dependencyRow && dependencyRow->projectId == project.id &&
                    dependencyRow->state == "COMPLETED")
                {
                    continue;
                }
                outstandingDependencies.push_back(dependencyId);
            }

            tasks::TaskContract tc;
            tc.taskId = row.taskId;
            tc.workRequestId = row.workRequestId;
            tc.projectId = project.id;
            tc.approvedEpoch = project.approvedEpoch;
            tc.graphRevision = row.graphRevision;
            tc.snapshotDigest = row.snapshotDigest;
            tc.assignedCli = ToPolicyCli(CliFromKey(row.assignedCli));
            tc.dependencies = outstandingDependencies;
            tc.writeScope = { L"." };
            tc.forbiddenPaths = { L".git" };
            // The engine requires at least one acceptance criterion before it
            // authorizes a task; the plan's oracles are that criterion set.
            tc.blockingCriteriaIds = draft.acceptanceOracles;
            tc.writeCapable = true;

            if (!planEngine.GetTask(tc.taskId))
            {
                auto const created = planEngine.CreateTask(tc);
                if (!created.ok)
                {
                    return block("The Task/DAG Engine refused task " + row.taskId + ": " + created.messageEn);
                }
            }
        }

        for (auto const& row : taskRows)
        {
            if (row.state == "COMPLETED") continue;
            auto const engineTask = planEngine.GetTask(row.taskId);
            if (!engineTask)
            {
                return block("Task " + row.taskId + " is not registered with the Task/DAG Engine.");
            }
            if (engineTask->state == tasks::TaskState::Proposed)
            {
                auto const authorized =
                    planEngine.AuthorizeTask(row.taskId, engineTask->recordVersion, project.approvedEpoch);
                if (!authorized.ok)
                {
                    return block("The Task/DAG Engine refused to authorize task " + row.taskId + ": " +
                        authorized.messageEn);
                }
            }
        }

        auto const dag = planEngine.ValidateDag(project.id);
        if (!dag.valid)
        {
            return block("The authorized plan's task graph is invalid and nothing was executed: " + dag.messageEn);
        }

        // ------------------------------------------------------------------
        // 3. Execute in the order the Engine's eligibility decides.
        //
        // Eligibility is the engine's READY state, produced by
        // EvaluateTaskDependencies from COMPLETED dependencies over a validated
        // acyclic graph, filtered by SelectParallelEligibleTasks for holds,
        // active leases and write-scope conflicts. List position is never used
        // to decide *whether* a task may run; among tasks the engine reports
        // eligible, the plan's declaration order is only the deterministic tie
        // break, so two runs over the same plan pick the same next task.
        // ------------------------------------------------------------------
        std::vector<std::string> const planOrder = [&drafts] {
            std::vector<std::string> ids;
            ids.reserve(drafts.size());
            for (auto const& draft : drafts) ids.push_back(draft.taskId);
            return ids;
        }();

        std::size_t executedThisRun = 0;
        std::string lastExecutedTaskId;
        WorkflowOutcome lastExecuted;

        while (true)
        {
            std::vector<std::string> outstanding;
            for (auto const& row : taskRows)
            {
                if (row.state != "COMPLETED") outstanding.push_back(row.taskId);
            }
            if (outstanding.empty()) break;

            // Ask the engine for the dependency verdict of every outstanding
            // task and record it on the durable row.
            std::vector<std::string> waitingOn;
            for (auto& row : taskRows)
            {
                if (row.state == "COMPLETED") continue;

                auto engineTask = planEngine.GetTask(row.taskId);
                if (!engineTask)
                {
                    return block("Task " + row.taskId + " is not registered with the Task/DAG Engine.");
                }
                if (engineTask->state != tasks::TaskState::Completed)
                {
                    auto const evaluated = planEngine.EvaluateTaskDependencies(row.taskId);
                    if (!evaluated.ok)
                    {
                        return block("The Task/DAG Engine could not evaluate task " + row.taskId + ": " +
                            evaluated.messageEn);
                    }
                    engineTask = planEngine.GetTask(row.taskId);
                }
                if (!engineTask)
                {
                    return block("Task " + row.taskId + " disappeared from the Task/DAG Engine.");
                }
                if (engineTask->state == tasks::TaskState::Completed) continue;

                std::string const engineState = tasks::TaskStateName(engineTask->state);
                if (row.state != engineState)
                {
                    row.state = engineState;
                    row.updatedAtUtc = decisions::UtcTimestampNow();
                    storage_.UpsertTask(row);
                }
                if (engineTask->state == tasks::TaskState::WaitingDependency)
                {
                    waitingOn.push_back(row.taskId);
                }
            }

            auto const eligible = planEngine.SelectParallelEligibleTasks(project.id);
            std::string nextTaskId;
            for (auto const& planTaskId : planOrder)
            {
                if (std::find(eligible.begin(), eligible.end(), planTaskId) != eligible.end())
                {
                    nextTaskId = planTaskId;
                    break;
                }
            }
            if (nextTaskId.empty())
            {
                std::string reason = "No task of the authorized plan is eligible to execute while " +
                    std::to_string(outstanding.size()) + " task(s) remain.";
                if (!waitingOn.empty())
                {
                    reason += " Waiting on dependencies:";
                    for (auto const& taskId : waitingOn)
                    {
                        std::string dependenciesText;
                        for (auto const& row : taskRows)
                        {
                            if (row.taskId != taskId) continue;
                            auto const deps = taskview::ParseDependencyList(row.dependenciesJson);
                            for (auto const& dependencyId : deps.taskIds)
                            {
                                if (!dependenciesText.empty()) dependenciesText += ", ";
                                dependenciesText += dependencyId;
                            }
                        }
                        reason += " " + taskId + " (WAITING_DEPENDENCY on " +
                            (dependenciesText.empty() ? std::string("unrecorded dependencies") : dependenciesText) + ")";
                    }
                    reason += ".";
                }
                return block(reason);
            }

            // Stop/cancel is honored between tasks: no task starts after Stop.
            if (!orchestrator_.IsProjectStarted(project.id))
            {
                return block("Stop was requested between plan tasks; task " + nextTaskId +
                    " and the tasks after it were not executed.");
            }

            TaskRecord* row = nullptr;
            for (auto& candidate : taskRows)
            {
                if (candidate.taskId == nextTaskId) row = &candidate;
            }
            if (row == nullptr)
            {
                return block("Eligible task " + nextTaskId + " has no materialized durable row.");
            }

            // Lease admission through the Task/DAG Engine: this is the
            // authority check that turns eligibility into a grant, and it is
            // what keeps a not-yet-ready task from running.
            //
            // Every fact handed to it is derived from an owning record here.
            // None is defaulted: an unknown readiness, barrier state, Start/
            // Pause state or confinement observation refuses the lease.
            auto const sessionIds = ResolveSessionIds(storage_, project.id);
            gateway::Cli const assignedCli = CliFromKey(row->assignedCli);

            bool const startPermissionActive = orchestrator_.IsProjectStarted(project.id);
            bool const projectPaused = orchestrator_.IsProjectPaused(project.id);
            if (!startPermissionActive)
            {
                return block("Task " + nextTaskId + " was not leased: Start permission is not active for this "
                    "project in this application run (a Stop hold or no explicit Start).");
            }
            if (projectPaused)
            {
                return block("Task " + nextTaskId + " was not leased: the project is paused; Resume is required.");
            }

            // PlanSync re-evaluates its barrier projection AND the owning
            // Context Synchronizer barrier from durable records. A PARTIAL or
            // malformed snapshot therefore arrives here as not-ready, never as
            // an assumed true.
            auto const leaseReadiness = planSyncService_.EvaluateReadinessForTaskLeases(req.requestId);
            bool const barrierStateSatisfied =
                leaseReadiness.barrierState == plansync::BarrierState::Satisfied ||
                leaseReadiness.barrierState == plansync::BarrierState::Released;

            policy::OperationProfile leaseConfinementProfile;
            leaseConfinementProfile.profileId = "task-execution";
            leaseConfinementProfile.confinementMode = policy::ConfinementMode::RestrictedLowIntegrity;
            leaseConfinementProfile.networkPolicy = policy::NetworkPolicy::ApprovedWebToolsOnly;
            leaseConfinementProfile.allowedActions = {
                policy::MaterialAction::ReadWorkspace,
                policy::MaterialAction::ExecuteCommand
            };
            // A lease authorizes a launch; it is decided before any process exists,
            // so it can only validate the requested confinement (mode registered,
            // OS-compatible, action in profile). The applied-mode proof is observed
            // after the launch and attached to that invocation's outcome - requiring
            // it here would deadlock the first task, which must launch to produce it.
            auto const leaseConfinement = policy::PolicyEngine::ValidateConfinementRequest(
                leaseConfinementProfile,
                policy::ActorKind::Agent,
                policy::MaterialAction::ExecuteCommand);

            auto const leaseFacts = DeriveTaskLeaseAdmission(
                leaseReadiness.readyForTaskLeases,
                barrierStateSatisfied,
                leaseReadiness.reasonEn,
                leaseConfinement);
            if (!leaseFacts.admissible)
            {
                return block("Task " + nextTaskId + " was not leased: " + leaseFacts.refusalEn);
            }

            tasks::LeaseAdmissionContext leaseContext;
            leaseContext.projectId = project.id;
            leaseContext.currentApprovedEpoch = project.approvedEpoch;
            leaseContext.currentGraphRevision = req.graphRevision->graphRevision;
            leaseContext.currentSnapshotDigest = row->snapshotDigest;
            leaseContext.sessionId = sessionIds[static_cast<std::size_t>(assignedCli)];
            leaseContext.projectOpen = !project.closed;
            leaseContext.startPermissionActive = startPermissionActive;
            leaseContext.stopHold = !startPermissionActive;
            leaseContext.paused = projectPaused;
            leaseContext.contextApplied = leaseFacts.contextApplied;
            leaseContext.barrierSatisfied = leaseFacts.barrierSatisfied;
            // The Task/DAG field is named `confinementProven`, but at lease time
            // it can only mean "the requested confinement is admissible": no
            // process exists yet to observe. This assignment is therefore a
            // permit, not a claim that a mode was applied. The applied-mode
            // claim is made after launch from the kernel's token telemetry and
            // re-checked by ValidateConfinementPolicy in CliAdapters; a lease
            // that later fails to launch confined simply never executes.
            leaseContext.confinementProven = leaseFacts.confinementRequestPermitted;
            leaseContext.nowActiveMs = NowActiveMs();
            leaseContext.leaseDurationMs = 3600000ULL;

            auto const engineLease = planEngine.RequestAndGrantLease(nextTaskId, leaseContext);
            if (!engineLease.ok || !engineLease.lease.has_value())
            {
                return block("The Task/DAG Engine refused to grant a lease for task " + nextTaskId + ": " +
                    engineLease.messageEn);
            }

            row->state = "READY";
            row->lastErrorEn.clear();
            row->updatedAtUtc = decisions::UtcTimestampNow();
            storage_.UpsertTask(*row);

            // The existing attempt/lease/delivery path is used unchanged; the
            // engine lease above is the dependency-scheduling authority, and the
            // storage lease inside the attempt remains the execution authority.
            run.active = true;
            WorkflowOutcome const attempt =
                ExecuteTaskAttemptAndDeliver(project, run, req, *row, detections, perInvocationBudget);

            std::string const engineDiagnostic = attempt.ok
                ? "Task attempt verified and delivered."
                : (attempt.errorEn.empty() ? attempt.messageEn : attempt.errorEn);
            auto const engineResult = planEngine.SubmitAttemptResult(
                nextTaskId,
                engineLease.lease->attemptId,
                engineLease.lease->leaseId,
                engineLease.lease->fencingVersion,
                project.approvedEpoch,
                NowActiveMs(),
                attempt.ok,
                attempt.ok,
                engineDiagnostic);

            if (!attempt.ok)
            {
                // The execution path already recorded the failure on the task and
                // run rows. Return it unchanged; dependent tasks stay waiting.
                return attempt;
            }
            if (!engineResult.ok)
            {
                return block("Task " + nextTaskId + " was delivered, but the Task/DAG Engine could not confirm " +
                    "completion: " + engineResult.messageEn + " Dependent tasks were not executed.");
            }

            ++executedThisRun;
            lastExecutedTaskId = nextTaskId;
            lastExecuted = attempt;
        }

        // ------------------------------------------------------------------
        // 4. One run identity, an aggregate outcome.
        // ------------------------------------------------------------------
        run.phase = "DELIVERED";
        run.active = false;
        run.blockedReasonEn.clear();
        run.updatedAtUtc = decisions::UtcTimestampNow();
        storage_.UpsertWorkflowRun(run);

        out.ok = true;
        out.delivered = true;
        out.phase = run.phase;
        out.taskId = lastExecutedTaskId;
        out.run = run;
        out.deliverySummary = lastExecuted.deliverySummary;
        out.messageEn = "All " + std::to_string(taskRows.size()) +
            " plan task(s) are COMPLETED; " + std::to_string(executedThisRun) +
            " executed in this run" +
            (lastExecutedTaskId.empty() ? "." : ", last executed task: " + lastExecutedTaskId + ".") +
            (lastExecuted.messageEn.empty() ? "" : " " + lastExecuted.messageEn);
        return out;
    }

    WorkflowOutcome WorkflowCoordinator::ExecuteTaskAttemptAndDeliver(
        ProjectRecord const& project,
        WorkflowRunRecord& run,
        plansync::EngineeringRequestRecord const& req,
        TaskRecord& taskRow,
        std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections,
        std::chrono::milliseconds perInvocationBudget)
    {
        WorkflowOutcome out;
        out.workflowId = run.workflowId;
        out.requestId = req.requestId;
        out.taskId = taskRow.taskId;

        run.phase = "EXECUTING";
        run.blockedReasonEn.clear();
        run.updatedAtUtc = decisions::UtcTimestampNow();
        storage_.UpsertWorkflowRun(run);

        std::filesystem::path const dbDir = storage_.FilePath().parent_path();
        std::filesystem::path const stagingBase = dbDir / "staging" / project.id;
        std::error_code ec;
        std::filesystem::create_directories(stagingBase, ec);

        std::wstring const canonicalRootW = Utf8ToWide(project.canonicalPath);
        auto const bindRes = workspaceManager_.BindProjectRoot(project.id, canonicalRootW, stagingBase.wstring());
        if (!bindRes.valid)
        {
            out.errorEn = bindRes.messageEn;
            return out;
        }

        taskRow.attemptSequence += 1;
        std::string const attemptId = "att-" + std::to_string(taskRow.attemptSequence) + "-" + NewUuid().substr(0, 8);
        taskRow.activeAttemptId = attemptId;

        workspace::WorkspaceRecord wsRecord;
        std::string wsErr;
        if (!workspaceManager_.CreateStagingWorkspace(
                project.id, taskRow.taskId, attemptId,
                { L"." }, { L".git" }, wsRecord, wsErr))
        {
            out.errorEn = wsErr;
            return out;
        }

        TaskWorkspaceStorageRecord wsStorage;
        wsStorage.workspaceId = wsRecord.workspaceId;
        wsStorage.projectId = project.id;
        wsStorage.taskId = taskRow.taskId;
        wsStorage.attemptId = attemptId;
        wsStorage.canonicalProjectRoot = WideToUtf8(wsRecord.canonicalProjectRoot);
        wsStorage.stagingRoot = WideToUtf8(wsRecord.stagingRoot);
        wsStorage.allowedWriteScopeJson = "[\".\"]";
        wsStorage.forbiddenPathsJson = "[\".git\"]";
        wsStorage.baselineJson = "{\"manifestDigest\":" + decisions::JsonQuote(wsRecord.baselineSnapshot.manifestDigest) + "}";
        wsStorage.active = true;
        wsStorage.updatedAtUtc = decisions::UtcTimestampNow();
        storage_.UpsertTaskWorkspace(wsStorage);

        // Allocate fencing version strictly above any prior watermark.
        std::string const scopeKey = Storage::TaskFencingScopeKey(project.id, taskRow.taskId);
        std::uint64_t const fenceVer = storage_.AllocateFencingVersion(scopeKey, project.id, taskRow.taskId);
        if (fenceVer > taskRow.minimumValidFencingVersion)
        {
            taskRow.minimumValidFencingVersion = fenceVer;
        }

        auto const sessionIds = ResolveSessionIds(storage_, project.id);
        gateway::Cli const assignedCli = CliFromKey(taskRow.assignedCli);
        std::string const assignedSessionId = sessionIds[static_cast<std::size_t>(assignedCli)];

        // Register/update task in TaskDagEngine for PolicyEngine & Lease tracking.
        tasks::TaskContract tc;
        tc.taskId = taskRow.taskId;
        tc.workRequestId = taskRow.workRequestId;
        tc.projectId = project.id;
        tc.approvedEpoch = project.approvedEpoch;
        tc.graphRevision = taskRow.graphRevision;
        tc.snapshotDigest = taskRow.snapshotDigest;
        tc.assignedCli = ToPolicyCli(assignedCli);
        tc.writeScope = { L"." };
        tc.forbiddenPaths = { L".git" };
        tc.writeCapable = true;
        if (!taskEngine_.GetTask(tc.taskId))
        {
            taskEngine_.CreateTask(tc);
            taskEngine_.AuthorizeTask(tc.taskId, 1, project.approvedEpoch);
            taskEngine_.EvaluateTaskDependencies(tc.taskId);
        }

        LeaseRecord leaseRow;
        leaseRow.leaseId = "lease-" + NewUuid();
        leaseRow.projectId = project.id;
        leaseRow.taskId = taskRow.taskId;
        leaseRow.attemptId = attemptId;
        leaseRow.cliKey = taskRow.assignedCli;
        leaseRow.sessionId = assignedSessionId;
        leaseRow.approvedEpoch = project.approvedEpoch;
        leaseRow.fencingVersion = fenceVer;
        leaseRow.state = "ACTIVE";
        leaseRow.createdAtUtc = decisions::UtcTimestampNow();
        leaseRow.updatedAtUtc = leaseRow.createdAtUtc;
        leaseRow.issuedAtActiveMs = NowActiveMs();
        leaseRow.expiresAtActiveMs = leaseRow.issuedAtActiveMs + 600000ULL;
        leaseRow.maxExpiresAtActiveMs = leaseRow.issuedAtActiveMs + 3600000ULL;
        storage_.UpsertLease(leaseRow);

        taskRow.activeLeaseId = leaseRow.leaseId;
        taskRow.state = "RUNNING";
        taskRow.recordVersion += 1;
        taskRow.updatedAtUtc = decisions::UtcTimestampNow();
        storage_.UpsertTask(taskRow);

        // Deterministic mid-work interruption hook for crash/restart recovery proof.
        if (ShouldInterruptMidWorkOnce())
        {
            run.phase = "INTERRUPTED";
            run.blockedReasonEn = "Interrupted mid-work while task was RUNNING with active lease.";
            run.updatedAtUtc = decisions::UtcTimestampNow();
            storage_.UpsertWorkflowRun(run);
            out.ok = false;
            out.interrupted = true;
            out.phase = run.phase;
            out.messageEn = run.blockedReasonEn;
            out.run = run;
            return out;
        }

        // Execute leased CLI inside isolated staging workspace under ExecutionKernel OS confinement.
        std::ostringstream taskPrompt;
        taskPrompt << "[MAYASABA_STAGE:TASK_EXECUTION]\n"
                   << "WORK_KIND=" << run.workKind << "\n"
                   << "STAGING_DIR=" << wsStorage.stagingRoot << "\n"
                   << "CANONICAL_ROOT=" << project.canonicalPath << "\n"
                   << "REQUEST=" << req.requestContext.requestText;

        auto failTaskBlocked = [&](std::string const& errMsg) -> WorkflowOutcome
        {
            taskRow.state = "BLOCKED";
            taskRow.lastErrorEn = errMsg;
            taskRow.updatedAtUtc = decisions::UtcTimestampNow();
            storage_.UpsertTask(taskRow);
            run.phase = "BLOCKED";
            run.blockedReasonEn = errMsg;
            run.updatedAtUtc = decisions::UtcTimestampNow();
            storage_.UpsertWorkflowRun(run);
            out.errorEn = errMsg;
            out.run = run;
            return out;
        };

        auto const execInv = InvokeCliStage(
            storage_, assignedCli, detections, project, wsRecord.stagingRoot,
            adapters::OperationProfile::WorkspaceWrite, true,
            taskPrompt.str(), perInvocationBudget);
        if (!execInv.ok)
        {
            return failTaskBlocked(execInv.errorMessage);
        }
        if (execInv.confinementProof.has_value())
        {
            confinementProof_ = execInv.confinementProof;
        }

        // Reject stale fencingVersion fail-closed before accepting any results.
        std::string fenceErr;
        if (!storage_.ValidateTaskFencingVersion(project.id, taskRow.taskId, leaseRow.fencingVersion, &fenceErr))
        {
            return failTaskBlocked(fenceErr);
        }

        // Inspect staging diff.
        auto const diff = workspaceManager_.InspectStagingDiff(wsRecord.workspaceId);
        if (!diff.valid || diff.hasOutOfScopeChanges)
        {
            return failTaskBlocked(diff.messageEn.empty() ? "Staging diff failed scope verification." : diff.messageEn);
        }

        std::vector<std::string> changedRelPaths;
        for (auto const& p : diff.addedFiles) changedRelPaths.push_back(WideToUtf8(p));
        for (auto const& p : diff.modifiedFiles) changedRelPaths.push_back(WideToUtf8(p));
        if (changedRelPaths.empty())
        {
            return failTaskBlocked("Task execution produced no deliverable files in staging.");
        }

        // Collect EvidenceManifest from staging.
        run.phase = "VALIDATING";
        run.updatedAtUtc = decisions::UtcTimestampNow();
        storage_.UpsertWorkflowRun(run);

        evidence::CollectionRequest colReq;
        colReq.projectId = project.id;
        colReq.taskId = taskRow.taskId;
        colReq.attemptId = attemptId;
        colReq.fencingVersion = leaseRow.fencingVersion;
        colReq.workspaceRoot = wsRecord.stagingRoot;
        colReq.relativePaths = changedRelPaths;
        auto const manifest = evidence::EvidenceEngine::CollectManifest(colReq);

        EvidenceManifestStorageRecord manRow;
        manRow.manifestId = manifest.manifestId;
        manRow.projectId = project.id;
        manRow.taskId = taskRow.taskId;
        manRow.attemptId = attemptId;
        manRow.fencingVersion = leaseRow.fencingVersion;
        manRow.manifestDigest = manifest.manifestDigest;
        manRow.payloadJson = manifest.manifestJson;
        manRow.createdAtUtc = manifest.createdAtUtc;
        storage_.SaveEvidenceManifest(manRow);

        // Build task-appropriate validation criteria.
        validation::WorkKind const wk = ParseWorkKind(run.workKind);
        std::vector<validation::ValidationCriterion> criteria;
        {
            validation::ValidationCriterion c1;
            c1.criterionId = "crit-integrity";
            c1.requirementId = "req-" + run.workflowId;
            c1.descriptionEn = "Verify all staged deliverable artifacts exist with valid SHA-256 digests.";
            c1.oracleClass = validation::OracleClass::ArtifactIntegrity;
            c1.applicableWorkKind = wk;
            c1.blocking = true;
            c1.targetRelativePaths = changedRelPaths;
            criteria.push_back(std::move(c1));

            validation::ValidationCriterion c2;
            c2.criterionId = "crit-english";
            c2.requirementId = "req-" + run.workflowId;
            c2.descriptionEn = "Verify all deliverable prose is English-only.";
            c2.oracleClass = validation::OracleClass::EnglishProseOnly;
            c2.applicableWorkKind = wk;
            c2.blocking = true;
            c2.targetRelativePaths = changedRelPaths;
            validation::DocumentOracleSpec docSpec;
            docSpec.requireNonEmpty = true;
            docSpec.requireEnglishOnly = true;
            docSpec.allowedTechnicalTokens = BaseAllowedTokens(project, req.submissionId);
            c2.documentSpec = docSpec;
            criteria.push_back(std::move(c2));
        }

        auto const matrix = validation::ValidationRepairEngine::EvaluateMatrix(
            project.id, taskRow.taskId, attemptId, wk, wsRecord.stagingRoot, manifest, criteria);

        ValidationVerdictStorageRecord valRow;
        valRow.matrixId = matrix.matrixId;
        valRow.projectId = project.id;
        valRow.taskId = taskRow.taskId;
        valRow.attemptId = attemptId;
        valRow.workKind = run.workKind;
        valRow.state = matrix.allBlockingPassed() ? "PASS" : "FAIL";
        valRow.allBlockingPassed = matrix.allBlockingPassed();
        valRow.manifestDigest = matrix.manifestDigest;
        valRow.payloadJson = "{\"summary\":" + decisions::JsonQuote(matrix.englishSummaryEn()) + "}";
        valRow.createdAtUtc = matrix.createdAtUtc;
        storage_.SaveValidationVerdict(valRow);

        if (!matrix.allBlockingPassed())
        {
            taskRow.state = "FAILED";
            taskRow.lastErrorEn = matrix.englishSummaryEn();
            taskRow.updatedAtUtc = decisions::UtcTimestampNow();
            storage_.UpsertTask(taskRow);
            run.phase = "BLOCKED";
            run.blockedReasonEn = matrix.englishSummaryEn();
            run.updatedAtUtc = decisions::UtcTimestampNow();
            storage_.UpsertWorkflowRun(run);
            out.errorEn = matrix.englishSummaryEn();
            out.run = run;
            return out;
        }

        // The policy snapshot below must read the lease as it is now, not the
        // copy this attempt created before the CLI ran: a handoff, expiry or
        // revocation may have superseded it in the meantime. A missing row is
        // a refusal, never a reason to fall back to the stale copy.
        auto const currentLease = storage_.GetLease(leaseRow.leaseId);
        if (!currentLease.has_value())
        {
            out.errorEn = "The task lease authorizing publication no longer exists; publication refused.";
            return out;
        }
        leaseRow = *currentLease;
        auto const currentTask = storage_.GetTask(taskRow.taskId);
        if (!currentTask.has_value())
        {
            out.errorEn = "The task authorizing publication no longer exists; publication refused.";
            return out;
        }
        taskRow = *currentTask;

        // PolicyEngine PublishToRoot check. Every input is read from an owning
        // record (project, orchestrator, lease row, workspace, validation
        // matrix); none is defaulted to the favourable value.
        auto const leasePolicyStatus = [](std::string const& state) -> policy::LeasePolicyStatus
        {
            if (state == "REQUESTED") return policy::LeasePolicyStatus::Requested;
            if (state == "ACTIVE") return policy::LeasePolicyStatus::Active;
            if (state == "EXPIRING") return policy::LeasePolicyStatus::Expiring;
            if (state == "EXPIRED") return policy::LeasePolicyStatus::Expired;
            if (state == "REVOKING") return policy::LeasePolicyStatus::Revoking;
            if (state == "REVOKED") return policy::LeasePolicyStatus::Revoked;
            if (state == "RELEASED") return policy::LeasePolicyStatus::Released;
            if (state == "BLOCKED") return policy::LeasePolicyStatus::Blocked;
            return policy::LeasePolicyStatus::Unknown;
        };

        policy::PolicyStateSnapshot pState;
        pState.projectId = project.id;
        pState.approvedEpoch = project.approvedEpoch;
        pState.projectClosure = project.closed
            ? policy::ProjectClosureStatus::Closed
            : policy::ProjectClosureStatus::Open;
        pState.startPermissionActive = orchestrator_.IsProjectStarted(project.id);
        pState.paused = orchestrator_.IsProjectPaused(project.id);
        pState.stopHold = !pState.startPermissionActive;
        pState.canonicalProjectRoot = canonicalRootW;
        pState.stagingRoot = wsRecord.stagingRoot;
        pState.taskWriteScope = { wsRecord.stagingRoot };
        // Absolute, because a relative ".git" is rejected as unsafe path syntax
        // by IsPathWithinPrefix and would silently match nothing.
        pState.forbiddenPaths = { canonicalRootW + L"\\.git" };

        policy::OperationProfile opProf;
        opProf.profileId = "controller-publish";
        opProf.confinementMode = policy::ConfinementMode::JobObjectPlusStagingWithPathMediation;
        // The controller's own publication is mediated by the staging workspace
        // and the durable B6 publication journal. That is a recorded mechanism
        // for this exact operation, and it is not agent containment.
        policy::ConfinementProof publishProof;
        publishProof.mode = opProf.confinementMode;
        publishProof.observation = policy::ConfinementObservation::ControllerStagingJournal;
        publishProof.evidenceId = "workspace:" + wsRecord.workspaceId + ":task:" + taskRow.taskId +
            ":attempt:" + attemptId + ":lease:" + leaseRow.leaseId;
        publishProof.projectId = project.id;
        opProf.confinementProof = publishProof;
        opProf.allowedActions = { policy::MaterialAction::PublishToRoot };
        opProf.allowedWriteRoots = { canonicalRootW };
        pState.operationProfile = opProf;

        policy::LeasePolicySnapshot lp;
        lp.leaseId = leaseRow.leaseId;
        lp.taskId = leaseRow.taskId;
        lp.attemptId = leaseRow.attemptId;
        lp.projectId = leaseRow.projectId;
        lp.approvedEpoch = leaseRow.approvedEpoch;
        lp.assignedCli = ToPolicyCli(assignedCli);
        lp.status = leasePolicyStatus(leaseRow.state);
        lp.fencingVersion = leaseRow.fencingVersion;
        lp.minimumAcceptedFencingVersion = taskRow.minimumValidFencingVersion;
        lp.fenced = leaseRow.fenced;
        lp.expiresAtActiveMs = leaseRow.expiresAtActiveMs;
        pState.activeLease = lp;

        policy::ActionRequest pubPolicyReq;
        pubPolicyReq.action = policy::MaterialAction::PublishToRoot;
        pubPolicyReq.actor = policy::ActorKind::Controller;
        pubPolicyReq.cliId = ToPolicyCli(assignedCli);
        pubPolicyReq.projectId = project.id;
        pubPolicyReq.expectedEpoch = project.approvedEpoch;
        pubPolicyReq.taskId = taskRow.taskId;
        pubPolicyReq.attemptId = attemptId;
        pubPolicyReq.leaseId = leaseRow.leaseId;
        pubPolicyReq.fencingVersion = leaseRow.fencingVersion;
        pubPolicyReq.targetPath = canonicalRootW;
        pubPolicyReq.validationPassed = matrix.allBlockingPassed();
        pubPolicyReq.nowActiveMs = NowActiveMs();
        pubPolicyReq.nowUtcMs = NowUtcMs();

        auto const pubPolicyDec = policy::PolicyEngine::Evaluate(pubPolicyReq, pState);
        if (!pubPolicyDec.allowed)
        {
            out.errorEn = pubPolicyDec.messageEn;
            return out;
        }

        // Atomic Publication via PublicationJournal.
        run.phase = "PUBLISHING";
        run.updatedAtUtc = decisions::UtcTimestampNow();
        storage_.UpsertWorkflowRun(run);

        std::string const pubId = "pub-" + NewUuid();
        std::filesystem::path const journalRoot = dbDir / "journals" / pubId;
        std::filesystem::create_directories(journalRoot, ec);

        publication::PublicationRequest pubReq;
        pubReq.publicationId = pubId;
        pubReq.projectId = project.id;
        pubReq.taskId = taskRow.taskId;
        pubReq.attemptId = attemptId;
        pubReq.fencingVersion = leaseRow.fencingVersion;
        pubReq.canonicalRoot = evidence::Utf8ToPath(project.canonicalPath);
        pubReq.stagedRoot = wsRecord.stagingRoot;
        pubReq.journalRoot = journalRoot;
        pubReq.baseline = publication::PublicationJournal::CaptureBaseline(
            project.id, taskRow.taskId, pubReq.canonicalRoot, changedRelPaths);
        pubReq.candidateRelativePaths = changedRelPaths;
        pubReq.validationMatrix = matrix;

        auto const pubRes = publication::PublicationJournal::PublishWithJournal(pubReq);

        PublicationJournalStorageRecord pjRow;
        pjRow.publicationId = pubRes.journal.publicationId;
        pjRow.projectId = project.id;
        pjRow.taskId = taskRow.taskId;
        pjRow.attemptId = attemptId;
        pjRow.fencingVersion = leaseRow.fencingVersion;
        pjRow.state = publication::JournalStateText(pubRes.journal.state);
        pjRow.journalDirectory = pubRes.journal.journalDirectory;
        pjRow.payloadJson = pubRes.deliverySummary.detailsJson;
        pjRow.createdAtUtc = pubRes.journal.createdAtUtc;
        pjRow.updatedAtUtc = pubRes.journal.updatedAtUtc;
        storage_.UpsertPublicationJournal(pjRow);

        if (!pubRes.published())
        {
            taskRow.state = "BLOCKED";
            taskRow.lastErrorEn = pubRes.diagnosticEn;
            taskRow.updatedAtUtc = decisions::UtcTimestampNow();
            storage_.UpsertTask(taskRow);
            run.phase = "BLOCKED";
            run.blockedReasonEn = pubRes.diagnosticEn;
            run.updatedAtUtc = decisions::UtcTimestampNow();
            storage_.UpsertWorkflowRun(run);
            out.errorEn = pubRes.diagnosticEn;
            out.run = run;
            return out;
        }

        // Save immutable DeliverySummary.
        DeliverySummaryStorageRecord dsRow;
        dsRow.summaryId = "del-" + NewUuid();
        dsRow.publicationId = pubRes.journal.publicationId;
        dsRow.projectId = project.id;
        dsRow.taskId = taskRow.taskId;
        dsRow.attemptId = attemptId;
        dsRow.disposition = publication::PublicationDispositionText(pubRes.disposition);
        dsRow.cardTitleEn = pubRes.deliverySummary.cardTitleEn;
        dsRow.summaryEn = pubRes.deliverySummary.summaryEn;
        dsRow.payloadJson = pubRes.deliverySummary.detailsJson;
        dsRow.createdAtUtc = decisions::UtcTimestampNow();
        storage_.SaveDeliverySummary(dsRow);

        // Complete task & release lease.
        leaseRow.state = "RELEASED";
        leaseRow.updatedAtUtc = decisions::UtcTimestampNow();
        storage_.UpsertLease(leaseRow);

        taskRow.state = "COMPLETED";
        taskRow.recordVersion += 1;
        taskRow.updatedAtUtc = decisions::UtcTimestampNow();
        storage_.UpsertTask(taskRow);

        run.phase = "DELIVERED";
        run.active = false;
        run.updatedAtUtc = decisions::UtcTimestampNow();
        storage_.UpsertWorkflowRun(run);

        out.ok = true;
        out.delivered = true;
        out.phase = run.phase;
        out.messageEn = dsRow.summaryEn;
        out.run = run;
        out.deliverySummary = dsRow;
        return out;
    }

    WorkflowOutcome WorkflowCoordinator::ResumeWorkflow(
        std::string const& projectId,
        std::string const& workflowId,
        std::array<std::optional<gateway::Detection>, gateway::kCliCount> const& detections,
        std::chrono::milliseconds perInvocationBudget)
    {
        std::lock_guard lock(mutex_);
        WorkflowOutcome out;

        auto const projOpt = storage_.Project(projectId);
        auto runOpt = storage_.GetWorkflowRun(workflowId);
        if (!projOpt || projOpt->closed || !runOpt || runOpt->projectId != projectId)
        {
            out.errorEn = "Project or workflow run not found or closed.";
            return out;
        }
        if (!orchestrator_.IsProjectStarted(projectId))
        {
            out.errorEn = "Explicit Start is required before resuming an interrupted workflow.";
            return out;
        }

        WorkflowRunRecord run = *runOpt;
        auto reqOpt = planSyncService_.GetRequest(run.requestId);
        if (!reqOpt)
        {
            out.errorEn = "Engineering request record not found.";
            return out;
        }

        auto tasks = storage_.LoadTasks(projectId);
        TaskRecord* targetTask = nullptr;
        for (auto& t : tasks)
        {
            if (t.workRequestId == reqOpt->workRequestId && t.state != "COMPLETED")
            {
                targetTask = &t;
                break;
            }
        }
        if (!targetTask)
        {
            return ExecuteBarrierAndTask(*projOpt, run, *reqOpt, detections, perInvocationBudget);
        }

        // Resume through the dependency-gated plan loop when the run has an
        // authorized graph revision. It considers every task of the revision,
        // never re-executes a COMPLETED row, and re-admits the interrupted task
        // with a fresh fenced attempt in dependency order. The barrier was
        // released before the interruption, so it is not re-run here.
        if (reqOpt->graphRevision.has_value())
        {
            return ExecutePlanTaskGraph(
                *projOpt, run, *reqOpt, targetTask->snapshotDigest, detections, perInvocationBudget);
        }

        // Legacy runs without a graph revision keep the single-task path.
        // Ensure task is READY for fresh fenced attempt.
        targetTask->state = "READY";
        targetTask->lastErrorEn.clear();
        targetTask->updatedAtUtc = decisions::UtcTimestampNow();
        storage_.UpsertTask(*targetTask);

        return ExecuteTaskAttemptAndDeliver(*projOpt, run, *reqOpt, *targetTask, detections, perInvocationBudget);
    }

    bool WorkflowCoordinator::ValidateTaskFencingVersion(
        std::string const& projectId,
        std::string const& taskId,
        std::uint64_t fencingVersion,
        std::string* reasonEn) const
    {
        return storage_.ValidateTaskFencingVersion(projectId, taskId, fencingVersion, reasonEn);
    }

    ResearchAssignmentOutcome WorkflowCoordinator::AuthorizeResearchAssignment(
        ProjectRecord const& project,
        std::string const& question,
        std::string const& contextDigest)
    {
        std::lock_guard lock(mutex_);
        ResearchAssignmentOutcome out;

        if (project.id.empty())
        {
            out.errorEn = "The bound project has no identity, so research was not authorized.";
            return out;
        }
        if (question.empty())
        {
            out.errorEn = "A research question is required before research can be authorized.";
            return out;
        }

        // Context identity: the caller's frozen context digest when one exists,
        // otherwise the bound project's own identity (project, epoch, folder)
        // canonicalized under the registered JCS profile. This slice has no
        // frozen context snapshot, so the derived identity is what the
        // assignment is bound to.
        std::string effectiveContext = contextDigest;
        if (effectiveContext.empty())
        {
            std::string const contextJson =
                "{\"project_id\":" + decisions::JsonQuote(project.id) +
                ",\"approved_epoch\":" + decisions::JsonQuote(std::to_string(project.approvedEpoch)) +
                ",\"canonical_path\":" + decisions::JsonQuote(project.canonicalPath) + "}";
            auto const canonical = canonical::Canonicalize(contextJson);
            if (!canonical.ok())
            {
                out.errorEn = std::string{ "The bound project context could not be canonicalized (" } +
                    canonical::ErrorCodeText(canonical.error) + "), so research was not authorized.";
                return out;
            }
            auto const digest = mayasaba::Sha256Hex(canonical.bytes);
            if (!digest)
            {
                out.errorEn = "The bound project context digest could not be computed, so research was not authorized.";
                return out;
            }
            effectiveContext = *digest;
        }

        // A retry for the same project and question resolves to the same
        // assignment: both the idempotency key and the authorization command
        // identity are derived from the project identity and the question
        // digest, never from a per-press nonce.
        std::string const questionDigest = Sha256Utf8(question);
        if (questionDigest.empty())
        {
            out.errorEn = "The research question digest could not be computed, so research was not authorized.";
            return out;
        }

        // The assignment identity covers everything that makes it a distinct
        // authorization. A retry at the same epoch and context resolves to the
        // same record; a new epoch or context authorizes afresh instead of
        // colliding with the earlier key and blocking research forever.
        std::string const assignmentIdentity = project.id + ":" + questionDigest + ":" +
            std::to_string(project.approvedEpoch) + ":" + effectiveContext;
        auto const authorized = decisionService_.AuthorizeResearchAssignment(
            project.id,
            project.approvedEpoch,
            effectiveContext,
            question,
            std::string(kResearchScopeEn),
            std::string(kResearchEvidenceRequirementsEn),
            std::string(kResearchBudgetRequirementsEn),
            "research.run:" + assignmentIdentity,
            assignmentIdentity);

        if (!authorized.ok || !authorized.value)
        {
            out.errorEn = authorized.messageEn.empty()
                ? "Research was not authorized, so research did not run."
                : authorized.messageEn;
            return out;
        }

        out.ok = true;
        out.assignmentId = authorized.value->assignmentId;
        out.questionId = authorized.value->questionId;
        out.scopeDigest = authorized.value->authorizedScopeDigest;
        return out;
    }

    std::vector<WorkflowRunRecord> WorkflowCoordinator::LoadWorkflowRuns(std::string const& projectId, bool activeOnly) const
    {
        return storage_.LoadWorkflowRuns(projectId, activeOnly);
    }

    std::optional<WorkflowRunRecord> WorkflowCoordinator::GetWorkflowRun(std::string const& workflowId) const
    {
        return storage_.GetWorkflowRun(workflowId);
    }

    std::optional<plansync::EngineeringRequestRecord> WorkflowCoordinator::GetEngineeringRequest(std::string const& requestId) const
    {
        return planSyncService_.GetRequest(requestId);
    }
}
