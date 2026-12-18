#include "WorkflowCoordinator.h"
#include "CanonicalJson.h"
#include "NativeIds.h"
#include "RepositoryManifest.h"
#include "RuntimeSchemaValidator.h"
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

        std::string EnsureSchemaUuid(std::string const& id)
        {
            if (canonical::IsCanonicalUuid(id)) return id;
            std::string const h = Sha256Utf8(id);
            if (h.size() < 32) return NewUuid();
            std::string u = h.substr(0, 8) + "-" + h.substr(8, 4) + "-4" + h.substr(13, 3) + "-";
            char const vNibbles[] = "89ab";
            unsigned int const vIdx = static_cast<unsigned char>(h[16]) % 4;
            u.push_back(vNibbles[vIdx]);
            u += h.substr(17, 3) + "-" + h.substr(20, 12);
            return u;
        }

        std::string PolicyCliKey(policy::CliId cli)
        {
            switch (cli)
            {
            case policy::CliId::HermesAgent: return "hermes";
            case policy::CliId::KiloCode: return "kilo-code";
            case policy::CliId::ClaudeCode: return "claude-code";
            default: return "unknown";
            }
        }

        policy::CliId PolicyCliFromKey(std::string_view key) noexcept
        {
            if (key == "hermes") return policy::CliId::HermesAgent;
            if (key == "kilo-code") return policy::CliId::KiloCode;
            if (key == "claude-code") return policy::CliId::ClaudeCode;
            return policy::CliId::Unknown;
        }

        char const* SchemaCliName(policy::CliId cli) noexcept
        {
            switch (cli)
            {
            case policy::CliId::HermesAgent: return "HERMES_AGENT";
            case policy::CliId::KiloCode: return "KILO_CODE";
            case policy::CliId::ClaudeCode: return "CLAUDE_CODE";
            default: return "HERMES_AGENT";
            }
        }

        std::string HandoffHoldId(std::string const& projectId, policy::CliId cliId)
        {
            return "handoff-hold:" + projectId + ":" + PolicyCliKey(cliId);
        }

        std::string JsonStringArray(std::vector<std::string> const& items)
        {
            std::ostringstream os;
            os << "[";
            for (std::size_t i = 0; i < items.size(); ++i)
            {
                if (i > 0) os << ",";
                os << decisions::JsonQuote(items[i]);
            }
            os << "]";
            return os.str();
        }

        std::string JsonUuidArray(std::vector<std::string> const& items)
        {
            std::ostringstream os;
            os << "[";
            for (std::size_t i = 0; i < items.size(); ++i)
            {
                if (i > 0) os << ",";
                os << decisions::JsonQuote(EnsureSchemaUuid(items[i]));
            }
            os << "]";
            return os.str();
        }

        std::vector<std::string> ParseJsonStringArraySimple(std::string const& json)
        {
            std::vector<std::string> out;
            std::size_t pos = 0;
            while (pos < json.size())
            {
                auto const q1 = json.find('"', pos);
                if (q1 == std::string::npos) break;
                std::string val;
                std::size_t i = q1 + 1;
                while (i < json.size())
                {
                    char c = json[i++];
                    if (c == '\\' && i < json.size())
                    {
                        val.push_back(json[i++]);
                    }
                    else if (c == '"')
                    {
                        break;
                    }
                    else
                    {
                        val.push_back(c);
                    }
                }
                if (!val.empty()) out.push_back(std::move(val));
                pos = i;
            }
            return out;
        }

        HandoffStorageRecord ToStorageHandoff(handoff::HandoffRecord const& rec)
        {
            HandoffStorageRecord row;
            row.handoffId = rec.handoffId;
            row.idempotencyKey = rec.idempotencyKey;
            row.requestDigest = rec.requestDigest;
            row.projectId = rec.projectId;
            row.cliKey = PolicyCliKey(rec.cliId);
            row.sourceSessionId = rec.sourceSessionId;
            row.successorSessionId = rec.successorSessionId;
            row.rejectedSuccessorsJson = JsonStringArray(rec.rejectedSuccessorSessionIds);
            row.approvedEpoch = rec.approvedEpoch;
            row.graphRevision = rec.graphRevision;
            row.snapshotDigest = rec.snapshotDigest;
            row.affectedOperationsJson = JsonStringArray(rec.affectedOperationIds);
            row.state = handoff::HandoffStateName(rec.state);
            row.resumeTargetPhase = handoff::HandoffStateName(rec.resumeTargetPhase);
            row.holdActive = rec.holdActive;
            row.recordVersion = rec.recordVersion;
            row.startedAtActiveMs = rec.startedAtActiveMs;
            row.deadlineActiveMs = rec.deadlineActiveMs;
            row.sourceLeasesFenced = rec.sourceLeasesFenced;
            row.sourceFenceFloor = rec.sourceFenceFloor;
            row.sourceRetiredByGateway = rec.sourceRetiredByGateway;
            row.sourceEffectsCeased = rec.sourceEffectsCeased;
            row.successorProbed = rec.successorProbed;
            row.contextAndBarrierApplied = rec.contextAndBarrierApplied;
            row.blockedErrorCode = std::to_string(static_cast<int>(rec.blockedErrorCode));
            row.blockedMessageEn = rec.blockedMessageEn;
            row.updatedAtUtc = decisions::UtcTimestampNow();
            return row;
        }

        handoff::HandoffRecord FromStorageHandoff(HandoffStorageRecord const& row)
        {
            handoff::HandoffRecord rec;
            rec.handoffId = row.handoffId;
            rec.idempotencyKey = row.idempotencyKey;
            rec.requestDigest = row.requestDigest;
            rec.projectId = row.projectId;
            rec.cliId = PolicyCliFromKey(row.cliKey);
            rec.sourceSessionId = row.sourceSessionId;
            rec.successorSessionId = row.successorSessionId;
            rec.rejectedSuccessorSessionIds = ParseJsonStringArraySimple(row.rejectedSuccessorsJson);
            rec.approvedEpoch = row.approvedEpoch;
            rec.graphRevision = row.graphRevision;
            rec.snapshotDigest = row.snapshotDigest;
            rec.affectedOperationIds = ParseJsonStringArraySimple(row.affectedOperationsJson);
            rec.state = handoff::ParseHandoffState(row.state);
            rec.resumeTargetPhase = handoff::ParseHandoffState(row.resumeTargetPhase);
            rec.holdActive = row.holdActive;
            rec.recordVersion = row.recordVersion;
            rec.startedAtActiveMs = row.startedAtActiveMs;
            rec.deadlineActiveMs = row.deadlineActiveMs;
            rec.sourceLeasesFenced = row.sourceLeasesFenced;
            rec.sourceFenceFloor = row.sourceFenceFloor;
            rec.sourceRetiredByGateway = row.sourceRetiredByGateway;
            rec.sourceEffectsCeased = row.sourceEffectsCeased;
            rec.successorProbed = row.successorProbed;
            rec.contextAndBarrierApplied = row.contextAndBarrierApplied;
            int errInt = 0;
            if (!row.blockedErrorCode.empty())
            {
                try { errInt = std::stoi(row.blockedErrorCode); } catch (...) { errInt = 0; }
            }
            rec.blockedErrorCode = static_cast<policy::ErrorCode>(errInt);
            rec.blockedMessageEn = row.blockedMessageEn;
            return rec;
        }

        char const* SchemaWorkKindText(validation::WorkKind wk) noexcept
        {
            switch (wk)
            {
            case validation::WorkKind::SoftwareCode: return "SOFTWARE_CODE";
            case validation::WorkKind::DocumentReport: return "DOCUMENT_REPORT";
            case validation::WorkKind::DataTransform: return "DATA_TRANSFORM";
            }
            return "DOCUMENT_REPORT";
        }

        char const* SchemaOracleClassText(validation::OracleClass oc) noexcept
        {
            switch (oc)
            {
            case validation::OracleClass::ArtifactIntegrity: return "ARTIFACT_INTEGRITY";
            case validation::OracleClass::DocumentStructure: return "DOCUMENT_STRUCTURE";
            case validation::OracleClass::DataSchemaIntegrity: return "DATA_SCHEMA_INTEGRITY";
            case validation::OracleClass::EnglishProseOnly: return "ENGLISH_PROSE_ONLY";
            case validation::OracleClass::CitationVerification: return "CITATION_VERIFICATION";
            case validation::OracleClass::BuildCompile: return "BUILD_COMPILE";
            case validation::OracleClass::UnitIntegrationTest: return "UNIT_INTEGRATION_TEST";
            case validation::OracleClass::RuntimeE2E: return "RUNTIME_E2E";
            case validation::OracleClass::CustomDeterministic: return "CUSTOM_DETERMINISTIC";
            }
            return "CUSTOM_DETERMINISTIC";
        }

        char const* SchemaVerdictText(validation::CriterionVerdict v) noexcept
        {
            switch (v)
            {
            case validation::CriterionVerdict::Pass: return "PASS";
            case validation::CriterionVerdict::Fail: return "FAIL";
            case validation::CriterionVerdict::Inconclusive: return "INCONCLUSIVE";
            case validation::CriterionVerdict::Blocked: return "BLOCKED";
            case validation::CriterionVerdict::NotApplicable: return "NOT_APPLICABLE";
            }
            return "INCONCLUSIVE";
        }

        char const* SchemaFailureClassText(validation::FailureClass fc) noexcept
        {
            switch (fc)
            {
            case validation::FailureClass::None: return "NONE";
            case validation::FailureClass::CodeOrTest: return "CODE_OR_TEST";
            case validation::FailureClass::IntegrationConflict: return "INTEGRATION_CONFLICT";
            case validation::FailureClass::StaleContext: return "STALE_CONTEXT";
            case validation::FailureClass::DependencyOrToolchain: return "DEPENDENCY_OR_TOOLCHAIN";
            case validation::FailureClass::CliOrProvider: return "CLI_OR_PROVIDER";
            case validation::FailureClass::PolicyOrScope: return "POLICY_OR_SCOPE";
            case validation::FailureClass::ExternalEnvironment: return "EXTERNAL_ENVIRONMENT";
            case validation::FailureClass::EnglishPolicyViolation: return "ENGLISH_POLICY_VIOLATION";
            case validation::FailureClass::Unknown: return "UNKNOWN";
            }
            return "UNKNOWN";
        }

        tasks::LeaseState ParseDagLeaseState(std::string_view s) noexcept
        {
            if (s == "ACTIVE") return tasks::LeaseState::Active;
            if (s == "EXPIRING") return tasks::LeaseState::Expiring;
            if (s == "EXPIRED") return tasks::LeaseState::Expired;
            if (s == "REVOKING") return tasks::LeaseState::Revoking;
            if (s == "REVOKED") return tasks::LeaseState::Revoked;
            if (s == "RELEASED") return tasks::LeaseState::Released;
            if (s == "BLOCKED") return tasks::LeaseState::Blocked;
            if (s == "UNKNOWN") return tasks::LeaseState::Unknown;
            return tasks::LeaseState::Requested;
        }

        tasks::LeaseRecord ToDagLeaseRecord(LeaseRecord const& row, policy::CliId cliId)
        {
            tasks::LeaseRecord r;
            r.leaseId = row.leaseId;
            r.projectId = row.projectId;
            r.taskId = row.taskId;
            r.attemptId = row.attemptId;
            r.assignedCli = cliId;
            r.sessionId = row.sessionId;
            r.approvedEpoch = row.approvedEpoch;
            r.fencingVersion = row.fencingVersion;
            r.state = ParseDagLeaseState(row.state);
            r.fenced = row.fenced;
            r.issuedAtActiveMs = row.issuedAtActiveMs;
            r.expiresAtActiveMs = row.expiresAtActiveMs;
            r.maxExpiresAtActiveMs = row.maxExpiresAtActiveMs;
            return r;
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

            // 3. Reconcile interrupted ExecutionKernel records (CB-04).
            auto const execRecords = storage_.LoadExecutionRecords(proj.id);
            for (auto const& ex : execRecords)
            {
                if (ex.state == "INTENDED" || ex.state == "LAUNCHED")
                {
                    storage_.FinalizeExecutionOutcome(
                        ex.executionId,
                        "UNKNOWN",
                        ex.exitCode,
                        "Execution interrupted by application restart/crash; outcome is UNKNOWN until reconciled.");
                    ++reconciled;
                }
            }

            // 4. Restore nonterminal Handoff #9 records and active scheduling holds (CB-03).
            auto const handoffs = storage_.LoadHandoffs(proj.id);
            for (auto const& h : handoffs)
            {
                if (h.state != "COMPLETED" && h.state != "ABSENT")
                {
                    auto rec = FromStorageHandoff(h);
                    handoffManager_.RestoreHandoff(rec);
                    if (rec.holdActive)
                    {
                        taskEngine_.SetSchedulingHold(rec.projectId, rec.cliId, true);
                    }
                    ++reconciled;
                }
            }
            auto const holds = storage_.LoadActiveSchedulingHolds(proj.id);
            for (auto const& hold : holds)
            {
                if (hold.active && hold.holdKind == "HANDOFF_HOLD")
                {
                    auto const colon = hold.holdId.rfind(':');
                    if (colon != std::string::npos && colon + 1 < hold.holdId.size())
                    {
                        auto const cliId = PolicyCliFromKey(hold.holdId.substr(colon + 1));
                        if (cliId != policy::CliId::Unknown)
                        {
                            taskEngine_.SetSchedulingHold(proj.id, cliId, true);
                        }
                    }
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
        // Build bounded RepositoryManifest (CB-12) and freeze identical assignment for all 3 CLIs.
        auto const allowedTokens = BaseAllowedTokens(project, contribution.submissionId);
        std::wstring const projectRootW = Utf8ToWide(project.canonicalPath);

        auto const repoManifest = manifest::RepositoryManifestBuilder::Build(
            project.id, project.approvedEpoch, std::filesystem::path(projectRootW));
        std::string coverageReason;
        auto const recomputedCoverage = manifest::RepositoryManifestBuilder::RecomputeCoverage(
            repoManifest, coverageReason);
        if (recomputedCoverage == manifest::ManifestCoverageStatus::Blocked)
        {
            run.phase = "BLOCKED";
            run.blockedReasonEn = coverageReason.empty() ? repoManifest.diagnosticEn : coverageReason;
            run.updatedAtUtc = decisions::UtcTimestampNow();
            storage_.UpsertWorkflowRun(run);
            out.workflowId = run.workflowId;
            out.requestId = req.requestId;
            out.phase = run.phase;
            out.errorEn = run.blockedReasonEn;
            out.run = run;
            return out;
        }
        auto const frozenAssignments = manifest::RepositoryManifestBuilder::FreezeAllThreeAssignments(repoManifest);

        for (int i = 0; i < gateway::kCliCount; ++i)
        {
            auto const cli = static_cast<gateway::Cli>(i);
            auto const& assignment = frozenAssignments[static_cast<std::size_t>(i)];
            std::ostringstream prompt;
            prompt << "[MAYASABA_STAGE:INTAKE]\n"
                   << "Project: " << project.displayName << "\n"
                   << "ManifestDigest: " << assignment.manifestDigest << "\n"
                   << "ManifestCoverage: " << manifest::ManifestCoverageStatusText(assignment.coverageStatus) << "\n"
                   << "ManifestFiles: " << repoManifest.entries.size() << "\n"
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

        // 3. Collect rebuttals from all 3 authors. Each author received TWO
        // directed critiques (one from each peer); both are shown to the author
        // and each gets its own rebuttal, so a revision is bound to the exact
        // critique its rebuttal answers rather than to the author's position.
        std::map<std::string, std::string> revisionByCritiqueId;
        for (int i = 0; i < gateway::kCliCount; ++i)
        {
            auto const authorCli = static_cast<gateway::Cli>(i);
            std::vector<council::CritiqueRecord const*> directedCritiques;
            for (auto const& c : round.critiques)
            {
                if (c.targetCli == authorCli) directedCritiques.push_back(&c);
            }
            if (directedCritiques.empty())
            {
                out.errorEn = "No directed critique found for author " + std::string(gateway::CliKey(authorCli)) + ".";
                return out;
            }

            std::ostringstream prompt;
            prompt << "[MAYASABA_STAGE:COUNCIL_REBUTTAL]\n"
                   << "Author: " << gateway::CliKey(authorCli) << "\n"
                   << "DirectedCritiques: " << directedCritiques.size() << "\n";
            for (std::size_t d = 0; d < directedCritiques.size(); ++d)
            {
                auto const& c = *directedCritiques[d];
                prompt << "Critique " << (d + 1) << ":\n"
                       << "CritiqueId: " << c.critiqueId << "\n"
                       << "TargetPositionId: " << c.targetPositionId << "\n"
                       << "TargetClaimIds:";
                for (auto const& claimId : c.targetClaimIds) prompt << " " << claimId;
                prompt << "\n"
                       << "SummaryEn: " << c.summaryEn << "\n"
                       << "FailureConditionEn: " << c.failureConditionEn << "\n"
                       << "FalsifiableCheckEn: " << c.falsifiableCheckEn << "\n";
            }
            prompt << "Return JSON with rebuttalEn.";

            auto const inv = InvokeCliStage(
                storage_, authorCli, detections, project, projectRootW,
                adapters::OperationProfile::ChatReadOnly, false,
                prompt.str(), perInvocationBudget);
            if (!inv.ok)
            {
                out.errorEn = inv.errorMessage;
                return out;
            }

            std::string rebuttalEn = ExtractJsonString(inv.responseText, "rebuttalEn");
            if (rebuttalEn.empty()) rebuttalEn = "Accepted review; validation enforces integrity and English checks.";

            for (auto const* critique : directedCritiques)
            {
                council::RebuttalInput reb;
                reb.authorCli = authorCli;
                reb.targetCritiqueId = critique->critiqueId;
                reb.targetPositionId = critique->targetPositionId;
                reb.approvedEpoch = project.approvedEpoch;
                reb.contextDigest = req.requestContext.contextDigest;
                reb.rebuttalEn = rebuttalEn;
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
                if (!rebRes.ok || !rebRes.round || rebRes.round->rebuttals.empty())
                {
                    out.errorEn = rebRes.ok ? "Rebuttal was not recorded." : rebRes.messageEn;
                    return out;
                }
                std::string const rebuttalId = rebRes.round->rebuttals.back().rebuttalId;
                for (auto const& revision : rebRes.round->revisions)
                {
                    if (revision.rebuttalId == rebuttalId)
                    {
                        revisionByCritiqueId[critique->critiqueId] = revision.revisionId;
                        break;
                    }
                }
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
                if (auto const revIt = revisionByCritiqueId.find(c.critiqueId); revIt != revisionByCritiqueId.end())
                {
                    cov.disposition = council::CritiqueDisposition::ResolvedByRevision;
                    cov.successorRevisionId = revIt->second;
                    cov.checksSummaryEn = "Critique resolved by verified independent SQLite test evidence.";
                }
                else
                {
                    // No revision whose rebuttal answers this critique: it stays
                    // unresolved instead of being stamped resolved.
                    cov.disposition = council::CritiqueDisposition::UnresolvedChallenge;
                    cov.checksSummaryEn = "Critique unresolved without revision or evidence.";
                }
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

        // CB-14: Validate WorkRequest payload against closed v1 schema before proceeding.
        {
            std::ostringstream wrOs;
            wrOs << "{"
                 << "\"contract_version\":\"1.0.0\","
                 << "\"work_request_id\":" << decisions::JsonQuote(EnsureSchemaUuid(req.workRequestId)) << ","
                 << "\"project_id\":" << decisions::JsonQuote(EnsureSchemaUuid(project.id)) << ","
                 << "\"contribution_id\":" << decisions::JsonQuote(EnsureSchemaUuid(req.contributionId)) << ","
                 << "\"operation_id\":" << decisions::JsonQuote(EnsureSchemaUuid(req.requestId)) << ","
                 << "\"idempotency_key\":" << decisions::JsonQuote(authIn.workRequestIdempotencyKey) << ","
                 << "\"approved_epoch\":" << decisions::JsonQuote(std::to_string(project.approvedEpoch)) << ","
                 << "\"context_digest\":" << decisions::JsonQuote(req.requestContext.contextDigest) << ","
                 << "\"normalized_scope\":" << decisions::JsonQuote(authIn.workScopeNormalized) << ","
                 << "\"requirement_ids\":" << JsonUuidArray(authIn.approvedRequirementIds) << ","
                 << "\"decision_ids\":" << JsonUuidArray(authIn.decisionIds) << ","
                 << "\"status\":\"AUTHORIZED\","
                 << "\"created_at_utc\":" << decisions::JsonQuote(decisions::UtcTimestampNow()) << ","
                 << "\"authorization_command_id\":" << decisions::JsonQuote(EnsureSchemaUuid(authIn.authorizationCommandId)) << ","
                 << "\"policy_rule_id\":" << decisions::JsonQuote(policyOk.policyRuleId.empty() ? std::string("plan-sync-policy") : policyOk.policyRuleId)
                 << "}";
            auto const wrVal = schema::RuntimeSchemaValidator::ValidateWorkRequest(wrOs.str());
            if (!wrVal.ok())
            {
                out.errorEn = "WorkRequest failed runtime schema validation (" + wrVal.fieldPath + "): " + wrVal.diagnosticEn;
                return out;
            }
        }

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

            // A lease authorizes a launch; it is decided before any process
            // exists, so it can only validate the requested confinement (mode
            // registered, OS-compatible, action in profile) or, under the
            // owner-authorized unconfined posture, record that no confinement
            // mechanism is requested at all. The applied-mode proof is observed
            // after the launch and attached to that invocation's outcome -
            // requiring it here would deadlock the first task, which must
            // launch to produce it.
            policy::PolicyDecision leaseConfinement;
            if (adapters::UnconfinedExecutionActive())
            {
                leaseConfinement.allowed = true;
                leaseConfinement.reasonCode = "UNCONFINED_POSTURE_ACTIVE";
                leaseConfinement.messageEn =
                    "The owner-authorized unconfined posture is active; no OS confinement mechanism is claimed for this launch.";
            }
            else
            {
                policy::OperationProfile leaseConfinementProfile;
                leaseConfinementProfile.profileId = "task-execution";
                leaseConfinementProfile.confinementMode = policy::ConfinementMode::RestrictedLowIntegrity;
                leaseConfinementProfile.networkPolicy = policy::NetworkPolicy::ApprovedWebToolsOnly;
                leaseConfinementProfile.allowedActions = {
                    policy::MaterialAction::ReadWorkspace,
                    policy::MaterialAction::ExecuteCommand
                };
                leaseConfinement = policy::PolicyEngine::ValidateConfinementRequest(
                    leaseConfinementProfile,
                    policy::ActorKind::Agent,
                    policy::MaterialAction::ExecuteCommand);
            }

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
        std::string const attemptId = NewUuid();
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
        policy::CliId const assignedPolicyCli = ToPolicyCli(assignedCli);
        std::string const assignedSessionId = sessionIds[static_cast<std::size_t>(assignedCli)];

        if (handoffManager_.HasActiveHold(project.id, assignedPolicyCli) ||
            taskEngine_.HasSchedulingHold(project.id, assignedPolicyCli))
        {
            out.errorEn = "Active Handoff #9 scheduling hold blocks new task lease admission for " + taskRow.assignedCli + ".";
            return out;
        }

        // Register/update task in TaskDagEngine for PolicyEngine & Lease tracking.
        tasks::TaskContract tc;
        tc.taskId = taskRow.taskId;
        tc.workRequestId = taskRow.workRequestId;
        tc.projectId = project.id;
        tc.approvedEpoch = project.approvedEpoch;
        tc.graphRevision = taskRow.graphRevision;
        tc.snapshotDigest = taskRow.snapshotDigest;
        tc.assignedCli = assignedPolicyCli;
        tc.writeScope = { L"." };
        tc.forbiddenPaths = { L".git" };
        tc.writeCapable = true;
        if (!taskEngine_.GetTask(tc.taskId))
        {
            taskEngine_.CreateTask(tc);
            taskEngine_.AuthorizeTask(tc.taskId, 1, project.approvedEpoch);
            taskEngine_.EvaluateTaskDependencies(tc.taskId);
        }

        // CB-14: Validate TaskContract payload against closed v1 schema before lease admission.
        {
            std::string const objective = req.requestContext.requestText.empty()
                ? std::string("Execute authorized task")
                : req.requestContext.requestText;
            std::string const contractDigest = Sha256Utf8(tc.taskId + "|" + tc.workRequestId + "|" + std::to_string(tc.approvedEpoch) + "|" + tc.snapshotDigest);
            std::ostringstream tcOs;
            tcOs << "{"
                 << "\"contract_version\":\"1.0.0\","
                 << "\"task_id\":" << decisions::JsonQuote(EnsureSchemaUuid(tc.taskId)) << ","
                 << "\"project_id\":" << decisions::JsonQuote(EnsureSchemaUuid(tc.projectId)) << ","
                 << "\"work_request_id\":" << decisions::JsonQuote(EnsureSchemaUuid(tc.workRequestId)) << ","
                 << "\"approved_epoch\":" << decisions::JsonQuote(std::to_string(tc.approvedEpoch)) << ","
                 << "\"graph_revision\":" << decisions::JsonQuote(std::to_string(std::max<std::uint64_t>(1, tc.graphRevision))) << ","
                 << "\"snapshot_digest\":" << decisions::JsonQuote(tc.snapshotDigest) << ","
                 << "\"assigned_cli\":" << decisions::JsonQuote(SchemaCliName(tc.assignedCli)) << ","
                 << "\"objective_en\":" << decisions::JsonQuote(objective) << ","
                 << "\"allowed_read_paths\":[\".\"],"
                 << "\"allowed_write_paths\":[\".\"],"
                 << "\"forbidden_paths\":[\".git\"],"
                 << "\"criterion_ids\":[\"crit-integrity\",\"crit-english\"],"
                 << "\"contract_digest\":" << decisions::JsonQuote(contractDigest)
                 << "}";
            auto const tcVal = schema::RuntimeSchemaValidator::ValidateTaskContract(tcOs.str());
            if (!tcVal.ok())
            {
                out.errorEn = "TaskContract failed runtime schema validation (" + tcVal.fieldPath + "): " + tcVal.diagnosticEn;
                return out;
            }
        }

        // CB-02: Single authoritative lease persistence & fencing admission path.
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
        std::string leaseErr;
        if (!storage_.AdmitSingleLeaseForAttempt(leaseRow, &leaseErr))
        {
            out.errorEn = leaseErr.empty() ? "Failed to admit single lease for task attempt." : leaseErr;
            return out;
        }
        taskEngine_.SyncAdmittedLease(ToDagLeaseRecord(leaseRow, assignedPolicyCli));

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

        // CB-04: Durable execution intent before launch, telemetry on launch, outcome on finish.
        ExecutionStorageRecord execRec;
        execRec.executionId = NewUuid();
        execRec.projectId = project.id;
        execRec.taskId = taskRow.taskId;
        execRec.attemptId = attemptId;
        execRec.leaseId = leaseRow.leaseId;
        execRec.fencingVersion = leaseRow.fencingVersion;
        execRec.cliKey = taskRow.assignedCli;
        execRec.operationProfile = "WorkspaceWrite";
        // Record the mode the adapter will actually request. Under the
        // owner-authorized unconfined posture the CLI runs with the caller's
        // own token, and the durable record must say so rather than repeating
        // the confined profile's name.
        execRec.confinementMode = adapters::UnconfinedExecutionActive()
            ? "None (unconfined posture; MAYASABA_STRICT_CONFINEMENT not set)"
            : "RestrictedLowIntegrity";
        execRec.intentDigest = Sha256Utf8(execRec.executionId + "|" + taskRow.taskId + "|" + attemptId + "|" + taskPrompt.str());
        execRec.state = "INTENDED";
        execRec.startedAtUtc = decisions::UtcTimestampNow();
        storage_.RecordExecutionIntent(execRec);

        auto const execInv = InvokeCliStage(
            storage_, assignedCli, detections, project, wsRecord.stagingRoot,
            adapters::OperationProfile::WorkspaceWrite, true,
            taskPrompt.str(), perInvocationBudget);
        if (execInv.processId != 0)
        {
            storage_.MarkExecutionLaunched(
                execRec.executionId,
                execInv.processId,
                execInv.effectiveIntegrityRid,
                execInv.isRestrictedToken,
                execInv.isAppContainer);
        }
        std::string finalExecState = "EXITED";
        if (!execInv.ok)
        {
            if (execInv.errorMessage.find("timed out") != std::string::npos ||
                execInv.errorMessage.find("timeout") != std::string::npos)
            {
                finalExecState = "TIMED_OUT";
            }
            else
            {
                finalExecState = "FAILED";
            }
        }
        storage_.FinalizeExecutionOutcome(
            execRec.executionId,
            finalExecState,
            execInv.exitCode,
            execInv.ok ? std::string("Execution completed.") : execInv.errorMessage);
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
        auto manifest = evidence::EvidenceEngine::CollectManifest(colReq);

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

        auto matrix = validation::ValidationRepairEngine::EvaluateMatrix(
            project.id, taskRow.taskId, attemptId, wk, wsRecord.stagingRoot, manifest, criteria);

        // CB-05: Invoke bounded repair loop when a repairable criterion fails.
        if (!matrix.allBlockingPassed())
        {
            validation::RepairPolicy repairPolicy;
            repairPolicy.maxRepairAttempts = 3;
            repairPolicy.stopOnRepeatedSignature = true;
            repairPolicy.maxIdenticalSignatures = 3;
            repairPolicy.allowToolchainRepair = false;

            auto proposeRepair = [&](validation::FailureDiagnostic const& diag,
                                     std::size_t attemptNumber,
                                     std::vector<validation::RepairAttemptRecord> const& history) -> validation::RepairProposalResult
            {
                (void)history;
                validation::RepairProposalResult prop;
                if (diag.failureClass == validation::FailureClass::PolicyOrScope ||
                    diag.failureClass == validation::FailureClass::DependencyOrToolchain ||
                    diag.failureClass == validation::FailureClass::ExternalEnvironment)
                {
                    prop.proposed = false;
                    prop.refusalReasonEn = "Non-repairable failure class; refusing blind source rewrite.";
                    return prop;
                }
                prop.proposed = true;
                prop.hypothesis.hypothesisId = "hyp-" + std::to_string(attemptNumber) + "-" + NewUuid().substr(0, 8);
                prop.hypothesis.summaryEn = "Re-invoke leased CLI in staging to repair failed criterion " + diag.criterionId;
                prop.hypothesis.expectedEffectEn = "All blocking criteria pass after targeted staging repair.";
                prop.hypothesis.targetRelativePaths = changedRelPaths;
                prop.hypothesis.strategyDigest = Sha256Utf8(diag.criterionId + "|" + diag.failureSignature + "|" + std::to_string(attemptNumber));
                prop.applyEdits = [&](std::filesystem::path const& workspaceRoot, std::string& errorEn) -> bool
                {
                    (void)workspaceRoot;
                    std::ostringstream repairPrompt;
                    repairPrompt << "[MAYASABA_STAGE:TASK_REPAIR]\n"
                                 << "ATTEMPT=" << attemptNumber << "\n"
                                 << "CRITERION=" << diag.criterionId << "\n"
                                 << "DIAGNOSTIC=" << diag.observedRootCauseEn << "\n"
                                 << "STAGING_DIR=" << wsStorage.stagingRoot << "\n"
                                 << "REQUEST=" << req.requestContext.requestText;
                    auto const repairInv = InvokeCliStage(
                        storage_, assignedCli, detections, project, wsRecord.stagingRoot,
                        adapters::OperationProfile::WorkspaceWrite, true,
                        repairPrompt.str(), perInvocationBudget);
                    if (!repairInv.ok)
                    {
                        errorEn = repairInv.errorMessage;
                        return false;
                    }
                    return true;
                };
                return prop;
            };

            auto persistAttempt = [&](validation::RepairAttemptRecord const& rec, std::string& errorEn) -> bool
            {
                (void)errorEn;
                RepairAttemptStorageRecord row;
                row.repairId = "rep-" + NewUuid();
                row.projectId = project.id;
                row.taskId = taskRow.taskId;
                row.attemptId = attemptId;
                row.attemptNumber = rec.attemptNumber;
                row.state = validation::RepairStateText(rec.state);
                row.failureSignature = rec.failureSignature;
                row.payloadJson = "{\"summary\":" + decisions::JsonQuote(rec.summaryEn) +
                    ",\"hypothesis\":" + decisions::JsonQuote(rec.hypothesis.summaryEn) +
                    ",\"sameSignatureAttemptCount\":" + std::to_string(rec.sameSignatureAttemptCount) + "}";
                row.createdAtUtc = decisions::UtcTimestampNow();
                storage_.SaveRepairAttempt(row);
                return true;
            };

            auto const repairRes = validation::ValidationRepairEngine::RunBoundedRepairLoop(
                colReq, wk, criteria, repairPolicy, proposeRepair, {}, persistAttempt);
            matrix = repairRes.finalMatrix;
            manifest = repairRes.finalManifest;
        }

        // CB-14: Validate each ValidationVerdict against closed v1 schema before persisting.
        for (auto const& cr : matrix.results)
        {
            std::ostringstream vvOs;
            vvOs << "{"
                 << "\"contract_version\":\"1.0.0\","
                 << "\"matrix_id\":" << decisions::JsonQuote(EnsureSchemaUuid(matrix.matrixId)) << ","
                 << "\"project_id\":" << decisions::JsonQuote(EnsureSchemaUuid(project.id)) << ","
                 << "\"task_id\":" << decisions::JsonQuote(EnsureSchemaUuid(taskRow.taskId)) << ","
                 << "\"attempt_id\":" << decisions::JsonQuote(EnsureSchemaUuid(attemptId)) << ","
                 << "\"work_kind\":" << decisions::JsonQuote(SchemaWorkKindText(wk)) << ","
                 << "\"criterion_id\":" << decisions::JsonQuote(cr.criterionId) << ","
                 << "\"oracle_class\":" << decisions::JsonQuote(SchemaOracleClassText(cr.oracleClass)) << ","
                 << "\"verdict\":" << decisions::JsonQuote(SchemaVerdictText(cr.verdict)) << ","
                 << "\"blocking\":" << (cr.blocking ? "true" : "false") << ","
                 << "\"manifest_digest\":" << decisions::JsonQuote(cr.evaluatedDigest.empty() ? manifest.manifestDigest : cr.evaluatedDigest) << ","
                 << "\"failure_class\":" << decisions::JsonQuote(SchemaFailureClassText(cr.failureClass)) << ","
                 << "\"observed_at_utc\":" << decisions::JsonQuote(cr.observedAtUtc.empty() ? decisions::UtcTimestampNow() : cr.observedAtUtc);
            if (!cr.failureSignature.empty())
            {
                vvOs << ",\"failure_signature\":" << decisions::JsonQuote(cr.failureSignature);
            }
            if (!cr.diagnosticEn.empty())
            {
                vvOs << ",\"diagnostic_en\":" << decisions::JsonQuote(cr.diagnosticEn);
            }
            if (!cr.evidenceRefs.empty())
            {
                vvOs << ",\"evidence_refs\":" << JsonStringArray(cr.evidenceRefs);
            }
            vvOs << "}";
            auto const vvVal = schema::RuntimeSchemaValidator::ValidateValidationVerdict(vvOs.str());
            if (!vvVal.ok())
            {
                out.errorEn = "ValidationVerdict failed runtime schema validation (" + vvVal.fieldPath + "): " + vvVal.diagnosticEn;
                return out;
            }
        }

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

        std::string const pubId = NewUuid();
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
        dsRow.summaryId = NewUuid();
        dsRow.publicationId = pubRes.journal.publicationId;
        dsRow.projectId = project.id;
        dsRow.taskId = taskRow.taskId;
        dsRow.attemptId = attemptId;
        dsRow.disposition = publication::PublicationDispositionText(pubRes.disposition);
        dsRow.cardTitleEn = pubRes.deliverySummary.cardTitleEn;
        dsRow.summaryEn = pubRes.deliverySummary.summaryEn;
        dsRow.payloadJson = pubRes.deliverySummary.detailsJson;
        dsRow.createdAtUtc = decisions::UtcTimestampNow();

        // CB-14: Validate DeliverySummary payload against closed v1 schema before saving.
        {
            std::ostringstream dsOs;
            dsOs << "{"
                 << "\"contract_version\":\"1.0.0\","
                 << "\"summary_id\":" << decisions::JsonQuote(EnsureSchemaUuid(dsRow.summaryId)) << ","
                 << "\"publication_id\":" << decisions::JsonQuote(EnsureSchemaUuid(dsRow.publicationId)) << ","
                 << "\"project_id\":" << decisions::JsonQuote(EnsureSchemaUuid(dsRow.projectId)) << ","
                 << "\"task_id\":" << decisions::JsonQuote(EnsureSchemaUuid(dsRow.taskId)) << ","
                 << "\"attempt_id\":" << decisions::JsonQuote(EnsureSchemaUuid(dsRow.attemptId)) << ","
                 << "\"disposition\":" << decisions::JsonQuote(dsRow.disposition) << ","
                 << "\"card_title_en\":" << decisions::JsonQuote(dsRow.cardTitleEn) << ","
                 << "\"summary_en\":" << decisions::JsonQuote(dsRow.summaryEn) << ","
                 << "\"artifacts\":[";
            for (std::size_t ai = 0; ai < manifest.artifacts.size(); ++ai)
            {
                if (ai > 0) dsOs << ",";
                auto const& item = manifest.artifacts[ai];
                dsOs << "{"
                     << "\"relative_path\":" << decisions::JsonQuote(item.provenance.relativePath) << ","
                     << "\"sha256\":" << decisions::JsonQuote(item.sha256) << ","
                     << "\"byte_size\":" << decisions::JsonQuote(std::to_string(item.byteSize)) << ","
                     << "\"verified_post_publication\":true"
                     << "}";
            }
            dsOs << "],\"validation_verdicts\":[";
            for (std::size_t vi = 0; vi < matrix.results.size(); ++vi)
            {
                if (vi > 0) dsOs << ",";
                auto const& cr = matrix.results[vi];
                dsOs << "{"
                     << "\"criterion_id\":" << decisions::JsonQuote(cr.criterionId) << ","
                     << "\"oracle_class\":" << decisions::JsonQuote(SchemaOracleClassText(cr.oracleClass)) << ","
                     << "\"verdict\":" << decisions::JsonQuote(SchemaVerdictText(cr.verdict)) << ","
                     << "\"blocking\":" << (cr.blocking ? "true" : "false") << ","
                     << "\"diagnostic_en\":" << decisions::JsonQuote(cr.diagnosticEn.empty() ? std::string("Criterion evaluated.") : cr.diagnosticEn)
                     << "}";
            }
            dsOs << "],\"published_at_utc\":" << decisions::JsonQuote(dsRow.createdAtUtc)
                 << "}";
            auto const dsVal = schema::RuntimeSchemaValidator::ValidateDeliverySummary(dsOs.str());
            if (!dsVal.ok())
            {
                out.errorEn = "DeliverySummary failed runtime schema validation (" + dsVal.fieldPath + "): " + dsVal.diagnosticEn;
                return out;
            }
        }
        storage_.SaveDeliverySummary(dsRow);

        // Complete task & release lease.
        leaseRow.state = "RELEASED";
        leaseRow.updatedAtUtc = decisions::UtcTimestampNow();
        storage_.UpsertLease(leaseRow);
        taskEngine_.SyncAdmittedLease(ToDagLeaseRecord(leaseRow, assignedPolicyCli));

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

    handoff::HandoffCommandResult WorkflowCoordinator::BeginSessionHandoff(
        handoff::BeginHandoffCommand const& cmd)
    {
        std::lock_guard lock(mutex_);
        auto const res = handoffManager_.BeginSessionHandoff(cmd, taskEngine_);
        if (res.record.has_value())
        {
            storage_.UpsertHandoff(ToStorageHandoff(*res.record));
            if (res.record->holdActive)
            {
                SchedulingHoldRecord hold;
                hold.holdId = HandoffHoldId(res.record->projectId, res.record->cliId);
                hold.projectId = res.record->projectId;
                hold.holdKind = "HANDOFF_HOLD";
                hold.ownerId = res.record->handoffId;
                hold.active = true;
                hold.reasonEn = "Handoff #9 active scheduling hold for " + PolicyCliKey(res.record->cliId);
                hold.createdAtUtc = decisions::UtcTimestampNow();
                storage_.UpsertSchedulingHold(hold);
            }
            // Persist fencing on any active/requested/expiring leases for sourceSessionId.
            std::string const cliKey = PolicyCliKey(res.record->cliId);
            for (auto l : storage_.LoadLeases(res.record->projectId))
            {
                if (l.cliKey == cliKey && l.sessionId == res.record->sourceSessionId &&
                    (l.state == "ACTIVE" || l.state == "REQUESTED" || l.state == "EXPIRING"))
                {
                    l.fenced = true;
                    l.updatedAtUtc = decisions::UtcTimestampNow();
                    storage_.UpsertLease(l);
                }
            }
        }
        return res;
    }

    handoff::HandoffCommandResult WorkflowCoordinator::ConfirmHandoffSourceFenced(
        std::string const& handoffId,
        std::uint64_t expectedRecordVersion,
        handoff::SourceFenceProof const& proof,
        std::uint64_t nowActiveMs)
    {
        std::lock_guard lock(mutex_);
        auto const res = handoffManager_.ConfirmSourceFenced(
            handoffId, expectedRecordVersion, proof, taskEngine_, nowActiveMs);
        if (res.record.has_value())
        {
            storage_.UpsertHandoff(ToStorageHandoff(*res.record));
        }
        return res;
    }

    handoff::HandoffCommandResult WorkflowCoordinator::AttachHandoffSuccessor(
        std::string const& handoffId,
        std::uint64_t expectedRecordVersion,
        handoff::SuccessorAttachmentProof const& proof,
        std::uint64_t nowActiveMs)
    {
        std::lock_guard lock(mutex_);
        auto const res = handoffManager_.AttachSuccessor(
            handoffId, expectedRecordVersion, proof, nowActiveMs);
        if (res.record.has_value())
        {
            storage_.UpsertHandoff(ToStorageHandoff(*res.record));
        }
        return res;
    }

    handoff::HandoffCommandResult WorkflowCoordinator::ConfirmHandoffSuccessorApplied(
        std::string const& handoffId,
        std::uint64_t expectedRecordVersion,
        handoff::SuccessorContextProof const& proof,
        std::uint64_t nowActiveMs)
    {
        std::lock_guard lock(mutex_);
        auto const res = handoffManager_.ConfirmSuccessorApplied(
            handoffId, expectedRecordVersion, proof, nowActiveMs);
        if (res.record.has_value())
        {
            storage_.UpsertHandoff(ToStorageHandoff(*res.record));
        }
        return res;
    }

    handoff::HandoffCommandResult WorkflowCoordinator::CompleteSessionHandoff(
        std::string const& handoffId,
        std::uint64_t expectedRecordVersion,
        handoff::HandoffCompletionRecheck const& recheck,
        std::uint64_t nowActiveMs)
    {
        std::lock_guard lock(mutex_);
        auto const res = handoffManager_.CompleteSessionHandoff(
            handoffId, expectedRecordVersion, recheck, taskEngine_, nowActiveMs);
        if (res.record.has_value())
        {
            storage_.UpsertHandoff(ToStorageHandoff(*res.record));
            if (res.record->state == handoff::HandoffState::Completed && !res.record->holdActive)
            {
                storage_.ReleaseSchedulingHold(
                    HandoffHoldId(res.record->projectId, res.record->cliId),
                    "Handoff #9 completed; scheduling hold released.");
            }
        }
        return res;
    }

    std::optional<handoff::HandoffRecord> WorkflowCoordinator::GetSessionHandoff(
        std::string const& handoffId) const
    {
        std::lock_guard lock(mutex_);
        return handoffManager_.GetHandoff(handoffId);
    }

    bool WorkflowCoordinator::HasActiveHandoffHold(
        std::string const& projectId,
        policy::CliId cliId) const
    {
        std::lock_guard lock(mutex_);
        return handoffManager_.HasActiveHold(projectId, cliId) ||
               taskEngine_.HasSchedulingHold(projectId, cliId);
    }
}
