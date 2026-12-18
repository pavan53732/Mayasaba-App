#include "CliAdapters.h"
#include "TurnOrchestrator.h"
#include "AgentGateway.h"
#include "ExecutionKernel.h"
#include "McfDispatcher.h"
#include "Sha256Hex.h"
#include "Storage.h"

#include <windows.h>
#include <aclapi.h>

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace mayasaba;

namespace
{
    void Require(bool cond, char const* msg)
    {
        if (!cond)
        {
            std::cerr << "FAIL: " << msg << "\n";
            std::exit(1);
        }
    }

    // For assertions about a returned reason: a bare `find() == npos` failure
    // would not say what the product actually returned, and the reason is the
    // evidence the assertion exists to check.
    void RequireText(std::string const& actual, char const* needle, char const* msg)
    {
        if (actual.find(needle) == std::string::npos)
        {
            std::cerr << "FAIL: " << msg << " (actual: \"" << actual << "\")\n";
            std::exit(1);
        }
    }

    std::wstring ExeDirectory()
    {
        wchar_t buf[MAX_PATH]{};
        DWORD const len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
        Require(len > 0 && len < MAX_PATH, "GetModuleFileNameW failed");
        return fs::path(std::wstring(buf, len)).parent_path().wstring();
    }

    fs::path MakeTempDir(std::wstring const& tag)
    {
        wchar_t tmp[MAX_PATH]{};
        DWORD const len = GetTempPathW(MAX_PATH, tmp);
        Require(len > 0 && len < MAX_PATH, "GetTempPathW failed");
        fs::path dir = fs::path(std::wstring(tmp, len)) /
            (L"mayasaba_orch_" + tag + L"_" + std::to_wstring(GetCurrentProcessId()));
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
        Require(!ec, "Failed to create temp directory");
        return dir;
    }

    struct ScopedDirCleanup
    {
        fs::path path;
        ~ScopedDirCleanup()
        {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    };

    struct ScopedEnvVar
    {
        std::string name;
        ScopedEnvVar(std::string n, std::string const& v) : name(std::move(n))
        {
            SetEnvironmentVariableA(name.c_str(), v.c_str());
        }
        ~ScopedEnvVar()
        {
            SetEnvironmentVariableA(name.c_str(), nullptr);
        }
    };

    std::string Utf8(std::wstring const& w)
    {
        if (w.empty()) return {};
        int const n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        std::string out(static_cast<std::size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
        return out;
    }

    Contribution PersistUserMessage(Storage& store, std::string const& projectId, std::string const& subId, std::string const& text)
    {
        std::string const staged = store.StageSubmission(projectId, subId, text);
        SaveContributionDetail detail;
        auto const disp = store.SaveContribution(projectId, staged, text, {}, detail);
        Require(disp == SaveDisposition::Saved, "SaveContribution must succeed");
        ContributionsQuery q;
        q.projectId = projectId;
        q.limit = 50;
        auto const page = store.ContributionsPaged(q);
        for (auto const& c : page.items)
        {
            if (c.submissionId == staged) return c;
        }
        Require(false, "Saved contribution not found in ContributionsPaged");
        return {};
    }

    gateway::Detection PinCliAndDetect(
        Storage& store, gateway::Cli cli, gateway::ExecutableIdentity const& id)
    {
        CliPinRecord pin;
        pin.cliKey         = std::string(gateway::CliKey(cli));
        pin.canonicalPath  = Utf8(id.canonicalPath);
        pin.stableIdentity = Utf8(id.stableIdentity);
        pin.sha256         = id.sha256;
        pin.updatedAt      = Utf8(id.observedUtc);
        store.SaveCliPin(pin);
        return gateway::Detect(cli, id.canonicalPath);
    }

    std::string OutboxState(Storage& store, std::string const& envelopeId)
    {
        auto const record = store.LoadMcfOutboxEnvelope(envelopeId);
        Require(record.has_value(), "The outbox envelope must exist");
        return record->ackState;
    }

    mcf::DispatchRequest MakeDispatchRequest(Storage& store, std::string const& projectId,
                                             std::string const& operationKey,
                                             std::string const& recipient = "hermes")
    {
        auto const project = store.Project(projectId);
        Require(project.has_value(), "A dispatch request requires an existing project");
        mcf::DispatchRequest request;
        request.projectId = projectId;
        request.approvedEpoch = std::to_string(project->approvedEpoch);
        request.sessionId = "dispatch-session";
        request.contributionId = "dispatch-contribution";
        request.contextDigest = "dispatch-context";
        request.operationKey = operationKey;
        request.orderingScope = "test-dispatch:" + operationKey;
        request.recipient = recipient;
        request.payloadType = "TestPrompt";
        request.payload = "{\"prompt\":\"hello\"}";
        return request;
    }
}

int wmain()
try
{
    std::cout << std::unitbuf;
    std::cerr << std::unitbuf;
    std::cout << "Mayasaba Layer 4 Adapters & TurnOrchestrator Verification\n";

    fs::path const root = MakeTempDir(L"suite");
    ScopedDirCleanup cleanup{ root };

    fs::path const mockSrc = fs::path(ExeDirectory()) / L"mock_cli.exe";
    Require(fs::exists(mockSrc), "mock_cli.exe must be built alongside turn_orchestration_tests.exe");

    fs::path const cliDir = root / L"clis";
    fs::path const projDir = root / L"workspace_a";
    fs::path const escapeDir = root / L"outside_dir";
    fs::create_directories(cliDir);
    fs::create_directories(projDir);
    fs::create_directories(escapeDir);

    fs::path const hermesExe = cliDir / L"hermes_ctrl.exe";
    fs::path const kiloExe = cliDir / L"kilo_ctrl.exe";
    fs::path const claudeExe = cliDir / L"claude_ctrl.exe";
    fs::copy_file(mockSrc, hermesExe, fs::copy_options::overwrite_existing);
    fs::copy_file(mockSrc, kiloExe, fs::copy_options::overwrite_existing);
    fs::copy_file(mockSrc, claudeExe, fs::copy_options::overwrite_existing);

    // ------------------------------------------------------------------
    // T-1: Session admission, SHA verification, confinement & switch guard
    // ------------------------------------------------------------------
    auto detH = gateway::Detect(gateway::Cli::Hermes, hermesExe.wstring());
    auto detK = gateway::Detect(gateway::Cli::KiloCode, kiloExe.wstring());
    auto detC = gateway::Detect(gateway::Cli::ClaudeCode, claudeExe.wstring());
    Require(detH.readiness == gateway::Readiness::Ready && detH.pinned.has_value(), "Hermes harness READY");
    Require(detK.readiness == gateway::Readiness::Ready && detK.pinned.has_value(), "Kilo harness READY");
    Require(detC.readiness == gateway::Readiness::Ready && detC.pinned.has_value(), "Claude harness READY");

    auto okAdm = adapters::VerifySessionAdmissionAndConfinement(
        gateway::Cli::Hermes, detH.pinned->canonicalPath, detH.pinned->sha256,
        projDir.wstring(), projDir.wstring());
    Require(okAdm.admitted, "Same canonical root must be admitted");
    // CliAdapters.h states the contract: admission runs before any process
    // exists, so it can validate the requested mechanism but never claim an
    // applied or effective confinement proof.
    Require(!okAdm.confinementProof.has_value(),
        "Admission must not claim a confinement proof it cannot observe");
    Require(okAdm.observedCapabilities.find("ChatReadOnly") != std::string::npos,
        "Admission reports the validated operation profile");

    auto subAdm = adapters::VerifySessionAdmissionAndConfinement(
        gateway::Cli::KiloCode, detK.pinned->canonicalPath, detK.pinned->sha256,
        projDir.wstring(), (projDir / L"sub").wstring());
    Require(!subAdm.admitted, "Non-existent execution subdir fails closed");
    // The exact cause matters: a refusal for any other reason would also make
    // `!admitted` true, so the bare boolean cannot discriminate this case.
    RequireText(subAdm.reasonEn, "Directory does not exist or cannot be opened",
        "A missing execution directory is refused as missing, not as a boundary escape");

    auto escAdm = adapters::VerifySessionAdmissionAndConfinement(
        gateway::Cli::ClaudeCode, detC.pinned->canonicalPath, detC.pinned->sha256,
        projDir.wstring(), escapeDir.wstring());
    Require(!escAdm.admitted, "Execution outside bound project root must be refused");
    RequireText(escAdm.reasonEn, "Execution directory escapes the authorized project root boundary",
        "An execution directory outside the bound root is refused as a boundary escape");

    auto shaMismatch = adapters::VerifySessionAdmissionAndConfinement(
        gateway::Cli::Hermes, detH.pinned->canonicalPath, std::string(64, '0'),
        projDir.wstring(), projDir.wstring());
    Require(!shaMismatch.admitted, "SHA-256 mismatch must be refused");
    Require(shaMismatch.reasonEn ==
            "The CLI executable changed on disk since its pin; re-probe before starting sessions.",
        "A SHA-256 mismatch is refused as a changed executable, not as a directory problem");

    std::cout << "  T-1 Session admission, SHA lock, and directory confinement ... PASS\n";

    // ------------------------------------------------------------------
    // T-2: Real native CLI output parsing (Hermes / Kilo / Claude)
    // ------------------------------------------------------------------
    {
        auto hOk = adapters::ParseCliOutput(
            gateway::Cli::Hermes,
            "{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"\"}\n"
            "Session: local-h1\n"
            "{\"type\":\"text\",\"text\":\"Hello \"}\n"
            "{\"type\":\"text\",\"text\":\"Hermes\"}\n"
            "{\"type\":\"result\",\"session_id\":\"local-h1\",\"exit_code\":0,\"text\":\"Final Hermes English reply.\"}",
            "", 0);
        Require(hOk.ok && hOk.responseText == "Final Hermes English reply." && hOk.observedSessionRef == "local-h1",
            "Hermes stream-json parse");

        auto hChunksOnly = adapters::ParseCliOutput(
            gateway::Cli::Hermes,
            "{\"type\":\"text\",\"text\":\"RES\"}\n"
            "{\"type\":\"text\",\"text\":\"UMED\"}\n"
            "{\"type\":\"result\",\"session_id\":\"local-h2\",\"exit_code\":0,\"text\":\"\"}",
            "", 0);
        Require(hChunksOnly.ok && hChunksOnly.responseText == "RESUMED" && hChunksOnly.observedSessionRef == "local-h2",
            "Hermes text-delta chunk accumulation fallback");

        auto hErr = adapters::ParseCliOutput(
            gateway::Cli::Hermes,
            "{\"type\":\"result\",\"exit_code\":1,\"error\":\"HTTP 401: Your authentication token is invalid\"}",
            "", 1);
        Require(!hErr.ok && hErr.errorMessage.find("401") != std::string::npos,
            "Hermes error preservation");

        auto kOk = adapters::ParseCliOutput(
            gateway::Cli::KiloCode,
            "{\"type\":\"step_start\",\"sessionID\":\"ses_k\"}\n"
            "{\"type\":\"text\",\"sessionID\":\"ses_k\",\"part\":{\"text\":\"Kilo reply body\"}}",
            "", 0);
        Require(kOk.ok && kOk.responseText == "Kilo reply body" && kOk.observedSessionRef == "ses_k",
            "Kilo JSONL parse");

        auto kErr = adapters::ParseCliOutput(
            gateway::Cli::KiloCode,
            "{\"type\":\"error\",\"sessionID\":\"ses_k\",\"error\":{\"data\":{\"message\":\"Failed catalog HTTP 401\"}}}",
            "", 0);
        Require(!kErr.ok && kErr.errorMessage.find("401") != std::string::npos,
            "Kilo error event must override exit 0");

        auto cOk = adapters::ParseCliOutput(
            gateway::Cli::ClaudeCode,
            "{\"type\":\"result\",\"is_error\":false,\"session_id\":\"cl_9\",\"result\":\"Claude response\"}",
            "", 0);
        Require(cOk.ok && cOk.responseText == "Claude response" && cOk.observedSessionRef == "cl_9",
            "Claude JSON parse");

        auto cErr = adapters::ParseCliOutput(
            gateway::Cli::ClaudeCode,
            "{\"type\":\"result\",\"is_error\":true,\"result\":\"API Error: 400 Invalid model name\"}",
            "", 1);
        Require(!cErr.ok && cErr.errorMessage.find("400") != std::string::npos,
            "Claude error parse");
    }
    std::cout << "  T-2 Native CLI JSON/JSONL error & success parsing ... PASS\n";

    // ------------------------------------------------------------------
    // T-3: End-to-end 3 turns -> rotation (Hermes -> Kilo -> Claude), isolation & peer reviews
    // ------------------------------------------------------------------
    fs::path const dbPath = root / L"store.db";
    fs::path const traceLog = root / L"mock_cli_trace.jsonl";
    {
        // When strict confinement is opted in, the mock CLI runs under
        // RestrictedLowIntegrity (Low-IL), so pre-create the test trace log file
        // outside the project root and label it Low-IL so mock_cli.exe can append
        // prompt traces while projDir stays Medium-IL. Under the default
        // unconfined posture the label is harmless.
        HANDLE tf = CreateFileW(traceLog.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        Require(tf != INVALID_HANDLE_VALUE, "Create trace log file");
        CloseHandle(tf);

        SID_IDENTIFIER_AUTHORITY mlAuth = SECURITY_MANDATORY_LABEL_AUTHORITY;
        PSID lowSid = nullptr;
        Require(AllocateAndInitializeSid(&mlAuth, 1, SECURITY_MANDATORY_LOW_RID, 0, 0, 0, 0, 0, 0, 0, &lowSid) != FALSE,
            "Allocate Low-IL SID for trace log");
        DWORD const aclBytes = static_cast<DWORD>(sizeof(ACL) + sizeof(SYSTEM_MANDATORY_LABEL_ACE) - sizeof(DWORD) + GetLengthSid(lowSid));
        std::vector<BYTE> saclBuf(aclBytes, 0);
        PACL sacl = reinterpret_cast<PACL>(saclBuf.data());
        Require(InitializeAcl(sacl, aclBytes, ACL_REVISION) != FALSE, "Init trace SACL");
        Require(AddMandatoryAce(sacl, ACL_REVISION, 0, SYSTEM_MANDATORY_LABEL_NO_WRITE_UP, lowSid) != FALSE, "Add Low-IL ACE");
        Require(SetNamedSecurityInfoW(const_cast<LPWSTR>(traceLog.c_str()), SE_FILE_OBJECT,
            LABEL_SECURITY_INFORMATION, nullptr, nullptr, nullptr, sacl) == ERROR_SUCCESS,
            "Apply Low-IL label to test trace log");
        FreeSid(lowSid);
    }
    ScopedEnvVar traceEnv("MAYASABA_MOCK_CLI_LOG", Utf8(traceLog.wstring()));

    Storage store(dbPath);
    std::string const projectId = store.BindProject(
        "00000000-0000-4000-8000-000000000001",
        "workspace_a",
        Utf8(projDir.wstring()));
    Require(!projectId.empty() && store.Project(projectId).has_value(), "BindProject must succeed");

    std::array<std::optional<gateway::Detection>, gateway::kCliCount> detections = { detH, detK, detC };
    orchestrator::TurnOrchestrator orch(store);

    // Before Start: ExecuteTurn must fail closed and wait for explicit Start
    Contribution c0 = PersistUserMessage(store, projectId, "00000000-0000-4000-8000-000000000101", "First prompt before Start.");
    auto preStart = orch.ExecuteTurn(projectId, c0, detections);
    Require(!preStart.completed && preStart.waitingForStart, "Turn before Start must hold");

    auto startOut = orch.ExplicitStart(projectId, detections);
    Require(startOut.ok && orch.IsProjectStarted(projectId) && startOut.sessions.size() == 3,
        "ExplicitStart must admit 3 project-scoped sessions");

    // Admission is not a launch (C08 #2): no CLI process was started by Start,
    // so every session must be recorded STARTING, never IDLE.
    Require(gateway::IsSessionAdmittedNotLaunched("STARTING") &&
            !gateway::IsSessionAdmittedNotLaunched("IDLE"),
        "Only STARTING is the admitted-not-launched value");
    {
        auto const admitted = store.LoadAgentSessions(projectId);
        Require(admitted.size() == 3, "Start must record exactly three durable session rows");
        for (auto const& s : admitted)
        {
            Require(s.state == "STARTING",
                "Admission alone must record STARTING; IDLE requires an observed launch and handshake");
            Require(s.lastError == gateway::kAdmittedNotLaunchedReason,
                "An admitted-not-launched session carries the registered English reason, not any non-empty text");
        }
        Require(startOut.summaryEn.find("IDLE") == std::string::npos,
            "The Start summary must not report IDLE sessions that were never launched");
        Require(startOut.summaryEn.find("STARTING") != std::string::npos,
            "The Start summary must report the admitted-not-launched state it recorded");
    }

    // Turn 0 (Writer: hermes)
    auto t0 = orch.ExecuteTurn(projectId, c0, detections);
    if (!t0.completed || !t0.reply.has_value())
    {
        std::cerr << "T0 blockedReasonEn=" << t0.blockedReasonEn
                  << " statusEn=" << t0.statusEn
                  << " turn.state=" << t0.turn.state
                  << " turn.failureReason=" << t0.turn.failureReason << "\n";
    }
    Require(t0.completed && t0.reply.has_value(), "Turn 0 must finalize");
    Require(t0.turn.turnOrdinal == 0 && t0.turn.writerCli == "hermes" && t0.reply->writerCli == "hermes",
        "Turn 0 rotating writer must be hermes");

    // The first turn actually launched each CLI through the Local Execution
    // Kernel and observed its native reply, which is the handshake that may
    // record IDLE. Before it, every session was STARTING.
    {
        auto const launched = store.LoadAgentSessions(projectId);
        Require(launched.size() == 3, "Three durable session rows after the first turn");
        for (auto const& s : launched)
        {
            Require(s.state == "IDLE",
                "A completed native invocation must record the observed IDLE handshake");
        }
    }

    // Verify zero cross-disclosure on Turn 0's first 3 lines of trace log
    {
        std::ifstream tf(traceLog);
        std::string line;
        int respCount = 0;
        while (std::getline(tf, line))
        {
            if (line.find("You are answering independently inside Mayasaba") != std::string::npos)
            {
                Require(line.find("===") == std::string::npos,
                    "Isolated response prompt must not contain other agents' replies");
                ++respCount;
            }
        }
        Require(respCount == 3, "Turn 0 must run 3 isolated response invocations");
    }

    // Turn 1 (Writer: kilo-code)
    Contribution c1 = PersistUserMessage(store, projectId, "00000000-0000-4000-8000-000000000102", "Second prompt checking writer rotation.");
    auto t1 = orch.ExecuteTurn(projectId, c1, detections);
    // Check reply presence before dereferencing it: `completed` is the outcome
    // under test, so a broken turn must report a clear failure rather than
    // crash on a null optional and hide which assertion was reached.
    Require(t1.completed && t1.reply.has_value() && t1.turn.turnOrdinal == 1 &&
            t1.turn.writerCli == "kilo-code" && t1.reply->writerCli == "kilo-code",
        "Turn 1 rotating writer must be kilo-code");

    // Turn 2 (Writer: claude-code)
    Contribution c2 = PersistUserMessage(store, projectId, "00000000-0000-4000-8000-000000000103", "Third prompt checking third writer slot.");
    auto t2 = orch.ExecuteTurn(projectId, c2, detections);
    Require(t2.completed && t2.reply.has_value() && t2.turn.turnOrdinal == 2 &&
            t2.turn.writerCli == "claude-code" && t2.reply->writerCli == "claude-code",
        "Turn 2 rotating writer must be claude-code");
    Require(store.LoadConsolidatedReplies(projectId).size() == 3, "Exactly 3 durable consolidated replies stored");

    std::cout << "  T-3 Three-turn rotation (Hermes -> Kilo -> Claude), isolation, & dual review ... PASS\n";

    // ------------------------------------------------------------------
    // T-4: Peer review BLOCK rev 0 -> full feedback routed -> rev 1 APPROVED
    // ------------------------------------------------------------------
    Contribution c3 = PersistUserMessage(store, projectId, "00000000-0000-4000-8000-000000000104",
        "Check revision flow TRIGGER_BLOCK_REV0 cleanly.");
    auto t3 = orch.ExecuteTurn(projectId, c3, detections);
    if (!t3.completed || !t3.reply.has_value())
    {
        std::cerr << "T3 blockedReasonEn=" << t3.blockedReasonEn << " state=" << t3.turn.state << "\n";
    }
    Require(t3.completed && t3.reply.has_value(), "Revision 1 turn must succeed after peer approval");
    Require(t3.turn.turnOrdinal == 3 && t3.turn.writerCli == "hermes" && t3.turn.revisionCount == 1,
        "Turn 3 must rotate back to hermes and record revisionCount=1");
    auto drafts3 = store.LoadChatReplyDrafts(t3.turn.turnId);
    Require(drafts3.size() == 2, "Must record rev 0 and rev 1 drafts");
    Require(t3.reply->finalDraftId == drafts3[1].draftId && t3.reply->finalDraftDigest == drafts3[1].bodyDigest,
        "Final reply must bind strictly to revision 1 draft digest");

    std::cout << "  T-4 Peer review BLOCK on rev 0 -> writer revision -> rev 1 approval ... PASS\n";

    // ------------------------------------------------------------------
    // T-5: English-only fail-closed gate (no partial/2-agent fallback)
    // ------------------------------------------------------------------
    Contribution c4 = PersistUserMessage(store, projectId, "00000000-0000-4000-8000-000000000105",
        "Check language gate TRIGGER_NON_ENGLISH rejection.");
    auto t4 = orch.ExecuteTurn(projectId, c4, detections);
    Require(!t4.completed && t4.turn.state == "BLOCKED", "Non-English agent output must BLOCK turn");
    Require(store.LoadChatReplyDrafts(t4.turn.turnId).empty(), "Language-blocked turn must not produce consolidated draft");
    auto res4 = store.LoadAgentChatResponses(t4.turn.turnId);
    bool sawLangBlocked = false;
    for (auto const& r : res4) if (r.status == "LANGUAGE_BLOCKED") sawLangBlocked = true;
    Require(sawLangBlocked, "Language-blocked status must be durably recorded");
    Require(IsEnglishAgentProse("Draft accurately reflects unanimous agreement across all three perspectives."),
        "Ordinary English peer-review prose with unanimous/perspectives must be admitted");
    Require(IsEnglishAgentProse(
        "All three independent responses agree that 2 + 2 equals 4. The draft faithfully represents "
        "the unanimous consensus with no omissions, unsupported claims, or preserved disagreement to surface."),
        "Ordinary English peer-review prose with consensus/omissions/unsupported/disagreement must be admitted");
    Require(!IsEnglishAgentProse("hola mundo") && !IsEnglishAgentProse("This is namaste sabko"),
        "Foreign and mixed-language prose must remain rejected");

    std::cout << "  T-5 Fail-closed English language gate without fallback ... PASS\n";

    // ------------------------------------------------------------------
    // T-5b: MCF-v2 dispatcher durability, idempotency, retry, Stop & ACK
    // ------------------------------------------------------------------
    {
        mcf::DispatcherPolicy policy;
        policy.waitFor = [](std::chrono::milliseconds) {};

        // The outbox is persisted and its attempt recorded before the transport
        // runs, and the reply is admitted before it is returned.
        {
            mcf::McfDispatcher dispatcher(store, policy);
            auto const request = MakeDispatchRequest(store, projectId, "dispatch-success");
            bool sawDurableAttempt = false;
            auto const out = dispatcher.Deliver(request,
                [&](McfOutboxRecord const& outbound) -> mcf::DeliveryAttempt
                {
                    auto const durable = store.LoadMcfOutboxEnvelope(outbound.envelope.envelopeId);
                    Require(durable.has_value(), "The outbox envelope must exist before delivery");
                    Require(durable->ackState == "SENDING", "The outbox attempt must be recorded before delivery");
                    Require(durable->envelope.sequence >= 1, "The outbox envelope must carry a durable sequence");
                    sawDurableAttempt = true;
                    mcf::DeliveryAttempt attempt;
                    attempt.ok = true;
                    attempt.responseText = "An English reply.";
                    attempt.observedSessionRef = "session-observed";
                    return attempt;
                });
            Require(sawDurableAttempt, "Delivery must run after the durable attempt");
            Require(canonical::IsCanonicalUuid(out.operationId),
                "The idempotency identity must be a canonical UUID");
            Require(out.delivered && out.responseText == "An English reply.",
                "Successful delivery must return the admitted reply");
            Require(OutboxState(store, out.envelopeId) == "ACKNOWLEDGED",
                "A delivered outbox envelope must be acknowledged");
            Require(store.LoadMcfInboxReceipt(out.responseEnvelopeId).has_value(),
                "The CLI reply must be admitted to the inbox before it is used");
        }

        // A repeated operation never invokes the transport twice.
        {
            mcf::McfDispatcher dispatcher(store, policy);
            auto const request = MakeDispatchRequest(store, projectId, "dispatch-duplicate");
            int invocations = 0;
            auto const first = dispatcher.Deliver(request,
                [&](McfOutboxRecord const&)
                {
                    ++invocations;
                    mcf::DeliveryAttempt a;
                    a.ok = true;
                    a.responseText = "first";
                    return a;
                });
            auto const second = dispatcher.Deliver(request,
                [&](McfOutboxRecord const&)
                {
                    ++invocations;
                    mcf::DeliveryAttempt a;
                    a.ok = true;
                    a.responseText = "second";
                    return a;
                });
            Require(first.delivered, "The first dispatch must deliver");
            Require(second.duplicate && !second.delivered, "A repeated dispatch must be a duplicate");
            Require(invocations == 1, "A duplicate operation must not invoke the transport again");
        }

        // A failing transport is retried and then dead-lettered.
        {
            mcf::DispatcherPolicy retryPolicy;
            retryPolicy.maxAttempts = 3;
            retryPolicy.backoffMs = { std::chrono::milliseconds(0),
                                      std::chrono::milliseconds(0),
                                      std::chrono::milliseconds(0) };
            retryPolicy.waitFor = [](std::chrono::milliseconds) {};
            mcf::McfDispatcher dispatcher(store, retryPolicy);
            auto const request = MakeDispatchRequest(store, projectId, "dispatch-retry");
            int invocations = 0;
            auto const out = dispatcher.Deliver(request,
                [&](McfOutboxRecord const&)
                {
                    ++invocations;
                    mcf::DeliveryAttempt a;
                    a.errorMessage = "transport refused";
                    return a;
                });
            Require(!out.delivered && out.deadLettered, "An exhausted delivery must be dead-lettered");
            Require(invocations == 3, "The dispatcher must stop at its attempt bound");
            Require(OutboxState(store, out.envelopeId) == "DEAD_LETTERED",
                "The outbox row must record the dead-letter disposition");
            Require(store.LoadMcfOutboxAttempts(out.envelopeId).size() == 3,
                "Every attempt must be recorded");
            bool deadLettered = false;
            for (auto const& dead : store.LoadMcfDeadLetters(projectId))
                if (dead.envelopeId == out.envelopeId) deadLettered = true;
            Require(deadLettered, "The dead letter must name the envelope");
        }

        // Explicit Stop during delivery is truthful: no reply, no retry, and a
        // terminal recorded state rather than a silent delivery.
        {
            mcf::McfDispatcher dispatcher(store, policy);
            auto const request = MakeDispatchRequest(store, projectId, "dispatch-stop");
            auto const out = dispatcher.Deliver(request,
                [&](McfOutboxRecord const&)
                {
                    mcf::DeliveryAttempt a;
                    a.cancelled = true;
                    a.errorMessage = "Cancelled by explicit Stop.";
                    return a;
                });
            Require(out.cancelled && !out.delivered, "A stopped delivery must not report success");
            Require(out.responseText.empty() && out.responseEnvelopeId.empty(),
                "A stopped delivery must produce no reply");
            Require(OutboxState(store, out.envelopeId) == "DEAD_LETTERED",
                "A stopped delivery must leave a terminal recorded state");
        }

        // No reply is produced from a message that was not acknowledged.
        {
            mcf::McfDispatcher dispatcher(store, policy);
            auto const request = MakeDispatchRequest(store, projectId, "dispatch-unacked");
            auto const out = dispatcher.Deliver(request,
                [&](McfOutboxRecord const& outbound)
                {
                    Require(store.AcknowledgeMcfOutboxEnvelope(outbound.envelope.envelopeId, ""),
                        "The test must be able to acknowledge the envelope independently");
                    mcf::DeliveryAttempt a;
                    a.ok = true;
                    a.responseText = "This reply must not be used.";
                    return a;
                });
            Require(!out.delivered, "A reply from an unacknowledged message must not be reported");
            Require(out.responseText.empty() && out.responseEnvelopeId.empty(),
                "An unacknowledged message must produce no reply");
        }

        std::cout << "  T-5b MCF-v2 dispatcher durability, idempotency, retry, Stop & acknowledgement ... PASS\n";
    }

    // ------------------------------------------------------------------
    // T-6: Explicit Stop immediate tree cancellation & Restart recovery
    // ------------------------------------------------------------------
    Contribution c5 = PersistUserMessage(store, projectId, "00000000-0000-4000-8000-000000000106",
        "Check immediate Stop TRIGGER_HANG cancellation.");
    orchestrator::TurnOutcome hangOut;
    std::thread worker([&]() {
        hangOut = orch.ExecuteTurn(projectId, c5, detections);
    });
    // Bounded poll for the hanging invocation to actually be running, instead
    // of a fixed sleep that turns scheduling jitter into a product failure:
    // mock_cli writes its invocation trace line before it hangs, so an observed
    // TRIGGER_HANG line proves the child was launched. Stop measures the tree it
    // can see, so issuing it before the launch would test the harness, not the
    // cancellation.
    bool hangInvocationObserved = false;
    {
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (std::chrono::steady_clock::now() < deadline)
        {
            std::ifstream tf(traceLog);
            std::string line;
            while (std::getline(tf, line))
            {
                if (line.find("TRIGGER_HANG") != std::string::npos)
                {
                    hangInvocationObserved = true;
                    break;
                }
            }
            if (hangInvocationObserved) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
    }
    if (!hangInvocationObserved)
    {
        // Join before reporting: a joinable std::thread destructor terminates.
        orch.ExplicitStop(projectId);
        worker.join();
        Require(false, "The hanging CLI invocation must be observed before Stop is issued");
    }
    auto const stopStart = std::chrono::steady_clock::now();
    auto stopOut = orch.ExplicitStop(projectId);
    worker.join();
    auto const stopElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - stopStart).count();

    Require(stopOut.ok && stopOut.cancelledTrees >= 1, "ExplicitStop must cancel active child tree");
    Require(hangOut.stopped && !hangOut.completed, "Stopped turn must not finalize");
    Require(!orch.IsProjectStarted(projectId), "Project Start permission must be revoked on Stop");
    {
        auto const postStopSessions = store.LoadAgentSessions(projectId);
        Require(postStopSessions.size() == 3, "3 sessions recorded after Stop");
        for (auto const& s : postStopSessions)
        {
            Require(s.stopHold && s.state == "STOPPED", "All sessions must retain stopHold=true and STOPPED after cancelled turn");
        }
    }
    Require(stopElapsedMs < 5000, "Stop must terminate child promptly without waiting for hang timeout");

    // Simulate app restart via second TurnOrchestrator instance & ReconcileOnLaunch
    orchestrator::TurnOrchestrator orchRestarted(store);
    orchRestarted.ReconcileOnLaunch();
    Require(!orchRestarted.IsProjectStarted(projectId), "Restarted instance must not retain Start permission");
    Contribution c6 = PersistUserMessage(store, projectId, "00000000-0000-4000-8000-000000000107", "After restart before Start.");
    auto postRestartHold = orchRestarted.ExecuteTurn(projectId, c6, detections);
    Require(!postRestartHold.completed && postRestartHold.waitingForStart,
        "After Stop/restart, turns wait for fresh ExplicitStart");

    auto reStart = orchRestarted.ExplicitStart(projectId, detections);
    Require(reStart.ok && orchRestarted.IsProjectStarted(projectId), "Fresh ExplicitStart must succeed after restart");
    auto c6Done = orchRestarted.ExecuteTurn(projectId, c6, detections);
    Require(c6Done.completed, "Turn completes cleanly after fresh Start");

    std::cout << "  T-6 Immediate Stop cancellation (" << stopElapsedMs << "ms) & restart recovery ... PASS\n";

    // ------------------------------------------------------------------
    // T-9: Project-scoped Start permission across A -> B -> A
    // ------------------------------------------------------------------
    {
        fs::path const dirA = root / L"switch_a";
        fs::path const dirB = root / L"switch_b";
        fs::create_directories(dirA);
        fs::create_directories(dirB);
        std::string const projA = store.BindProject(
            "00000000-0000-4000-8000-000000000201", "switch_a", Utf8(dirA.wstring()));
        std::string const projB = store.BindProject(
            "00000000-0000-4000-8000-000000000202", "switch_b", Utf8(dirB.wstring()));
        Require(!projA.empty() && !projB.empty() && projA != projB, "Two distinct projects must bind");

        auto const startA = orchRestarted.ExplicitStart(projA, detections);
        Require(startA.ok && orchRestarted.IsProjectStarted(projA), "Start(A) must admit A's sessions");

        // B inherits nothing from A: a turn in B waits for B's own Start even
        // though another project in the same application run is started.
        Contribution cB0 = PersistUserMessage(store, projB,
            "00000000-0000-4000-8000-000000000211", "B before its own Start.");
        auto const bBefore = orchRestarted.ExecuteTurn(projB, cB0, detections);
        Require(!bBefore.completed && bBefore.waitingForStart,
            "B must not inherit A's Start permission");

        auto const startB = orchRestarted.ExplicitStart(projB, detections);
        Require(startB.ok && orchRestarted.IsProjectStarted(projB), "Start(B) must admit B's sessions");
        Require(orchRestarted.IsProjectStarted(projA), "Starting B must not revoke A's permission");

        auto const sessionsA = store.LoadAgentSessions(projA);
        auto const sessionsB = store.LoadAgentSessions(projB);
        Require(sessionsA.size() == 3 && sessionsB.size() == 3,
            "Each project owns exactly its three sessions");
        for (auto const& a : sessionsA)
        {
            for (auto const& b : sessionsB)
            {
                Require(a.sessionId != b.sessionId, "Projects must never share session identity");
            }
        }

        // Returning to A reuses only after revalidation, and revalidation
        // never upgrades an unlaunched session to IDLE.
        auto const revalA = orchRestarted.RevalidateProjectSessions(projA, detections);
        Require(revalA.valid, "A's admitted sessions must revalidate on return");
        Require(revalA.sessions.size() == 3, "Revalidation must return A's three sessions");
        for (auto const& s : revalA.sessions)
        {
            Require(gateway::IsSessionAdmittedNotLaunched(s.state),
                "Revalidation must not upgrade an unlaunched session to IDLE");
        }

        // Explicit Stop revokes only the named project.
        auto const stopA = orchRestarted.ExplicitStop(projA);
        Require(stopA.ok && !orchRestarted.IsProjectStarted(projA), "Stop(A) must revoke A's permission");
        Require(orchRestarted.IsProjectStarted(projB), "Stop(A) must not revoke B's permission");
        auto const staleA = orchRestarted.RevalidateProjectSessions(projA, detections);
        Require(!staleA.valid, "A must require a fresh Start after Stop");

        auto const restartA = orchRestarted.ExplicitStart(projA, detections);
        Require(restartA.ok && orchRestarted.IsProjectStarted(projA),
            "A fresh Start(A) must be admitted after Stop and reconciliation");

        // A refused Start records no launched session: the admitted CLIs stay
        // STARTING, the refused one is FAILED, and none is IDLE. Asserting only
        // "not IDLE" would also pass for STOPPED, UNKNOWN or PAUSED, so it could
        // not tell the documented projection from a broken one.
        auto refusedDets = detections;
        refusedDets[static_cast<std::size_t>(gateway::Cli::ClaudeCode)].reset();
        auto const refused = orchRestarted.ExplicitStart(projA, refusedDets);
        Require(!refused.ok, "Start must refuse when one CLI detection is unavailable");
        Require(!orchRestarted.IsProjectStarted(projA),
            "A refused Start must leave no Start permission behind");
        Require(refused.sessions.size() == 3, "A refused Start still records one row per CLI");
        for (auto const& s : refused.sessions)
        {
            if (s.cliKey == gateway::CliKey(gateway::Cli::ClaudeCode))
            {
                Require(s.state == "FAILED",
                    "The CLI with no completed detection is recorded FAILED");
                RequireText(s.lastError, "detection has not completed",
                    "The refused CLI records the precise cause");
            }
            else
            {
                Require(s.state == "STARTING",
                    "A CLI admitted by the refused Start stays STARTING; only an observed launch is IDLE");
            }
        }
        RequireText(refused.failureReasonEn, "Claude Code CLI",
            "The Start refusal names the blocking CLI");
    }
    std::cout << "  T-9 Project-scoped Start permission across A -> B -> A ... PASS\n";

    // ------------------------------------------------------------------
    // T-7: Live machine CLI readiness & authentic diagnostic observation
    // ------------------------------------------------------------------
    auto liveH = gateway::Detect(gateway::Cli::Hermes, L"");
    auto liveK = gateway::Detect(gateway::Cli::KiloCode, L"");
    auto liveC = gateway::Detect(gateway::Cli::ClaudeCode, L"");
    std::cout << "  NOTE live-CLI Hermes: " << Utf8(std::wstring(gateway::ReadinessText(liveH.readiness)))
              << " (" << Utf8(liveH.reason) << ")\n";
    std::cout << "  NOTE live-CLI Kilo Code: " << Utf8(std::wstring(gateway::ReadinessText(liveK.readiness)))
              << " (" << Utf8(liveK.reason) << ")\n";
    std::cout << "  NOTE live-CLI Claude Code: " << Utf8(std::wstring(gateway::ReadinessText(liveC.readiness)))
              << " (" << Utf8(liveC.reason) << ")\n";

    bool const requireLiveHermesKilo = []() {
        wchar_t buf[16]{};
        DWORD const n = GetEnvironmentVariableW(L"MAYASABA_REQUIRE_LIVE_HERMES_KILO", buf, static_cast<DWORD>(std::size(buf)));
        return n > 0 && std::wstring_view(buf, n) == L"1";
    }();
    bool const requireLiveAllThree = []() {
        wchar_t buf[16]{};
        DWORD const n = GetEnvironmentVariableW(L"MAYASABA_REQUIRE_LIVE_ALL_THREE", buf, static_cast<DWORD>(std::size(buf)));
        return n > 0 && std::wstring_view(buf, n) == L"1";
    }();
    bool const requireHK = requireLiveHermesKilo || requireLiveAllThree;

    // Select a concrete Hermes candidate if D-11 returned a tie (without altering AgentGateway discovery rules).
    std::optional<gateway::ExecutableIdentity> liveHermesId = liveH.pinned;
    if (!liveHermesId.has_value() && !liveH.candidates.empty())
    {
        for (auto const& cand : liveH.candidates)
        {
            std::wstring p = cand.identity.canonicalPath;
            if (p.size() >= 10)
            {
                std::wstring tail = p.substr(p.size() - 10);
                for (auto& ch : tail) ch = static_cast<wchar_t>(towlower(ch));
                if (tail == L"hermes.exe")
                {
                    liveHermesId = cand.identity;
                    break;
                }
            }
        }
        if (!liveHermesId.has_value()) liveHermesId = liveH.candidates.front().identity;
    }

    if (liveHermesId.has_value())
    {
        adapters::InvocationRequest req;
        req.cli = gateway::Cli::Hermes;
        req.executablePath = liveHermesId->canonicalPath;
        req.expectedSha256 = liveHermesId->sha256;
        req.projectRoot = projDir.wstring();
        req.executionDirectory = projDir.wstring();
        req.projectId = projectId;
        req.prompt = "Reply with one word: READY";
        req.wallClock = std::chrono::milliseconds(120000);
        auto res = adapters::InvokeHeadlessTurn(req);
        std::cout << "  NOTE live-Hermes headless invoke ok=" << (res.ok ? 1 : 0)
                  << " elapsed=" << res.elapsed.count() << "ms"
                  << " session=" << res.observedSessionRef
                  << " detail=\"" << (res.ok ? res.responseText : res.errorMessage) << "\"\n";
        if (requireHK)
        {
            Require(res.ok && !res.responseText.empty() && !res.observedSessionRef.empty(),
                "Live Hermes headless turn must succeed with response text and session ID");
            req.sessionRef = res.observedSessionRef;
            req.prompt = "Reply with one word: RESUMED";
            auto res2 = adapters::InvokeHeadlessTurn(req);
            std::cout << "  NOTE live-Hermes headless resume ok=" << (res2.ok ? 1 : 0)
                      << " elapsed=" << res2.elapsed.count() << "ms"
                      << " session=" << res2.observedSessionRef
                      << " detail=\"" << (res2.ok ? res2.responseText : res2.errorMessage) << "\"\n";
            Require(res2.ok && !res2.responseText.empty() && res2.observedSessionRef == res.observedSessionRef,
                "Live Hermes headless resume must retain the same project session ID");
        }
    }
    if (liveK.readiness == gateway::Readiness::Ready && liveK.pinned)
    {
        adapters::InvocationRequest req;
        req.cli = gateway::Cli::KiloCode;
        req.executablePath = liveK.pinned->canonicalPath;
        req.expectedSha256 = liveK.pinned->sha256;
        req.projectRoot = projDir.wstring();
        req.executionDirectory = projDir.wstring();
        req.projectId = projectId;
        req.prompt = "Reply with one word: READY";
        req.wallClock = std::chrono::milliseconds(120000);
        auto res = adapters::InvokeHeadlessTurn(req);
        std::cout << "  NOTE live-Kilo headless invoke ok=" << (res.ok ? 1 : 0)
                  << " elapsed=" << res.elapsed.count() << "ms"
                  << " session=" << res.observedSessionRef
                  << " detail=\"" << (res.ok ? res.responseText : res.errorMessage) << "\"\n";
        if (requireHK)
        {
            Require(res.ok && !res.responseText.empty() && !res.observedSessionRef.empty(),
                "Live Kilo headless turn must succeed with response text and session ID");
            req.sessionRef = res.observedSessionRef;
            req.prompt = "Reply with one word: RESUMED";
            auto res2 = adapters::InvokeHeadlessTurn(req);
            std::cout << "  NOTE live-Kilo headless resume ok=" << (res2.ok ? 1 : 0)
                      << " elapsed=" << res2.elapsed.count() << "ms"
                      << " session=" << res2.observedSessionRef
                      << " detail=\"" << (res2.ok ? res2.responseText : res2.errorMessage) << "\"\n";
            Require(res2.ok && !res2.responseText.empty() && res2.observedSessionRef == res.observedSessionRef,
                "Live Kilo headless resume must retain the same project session ID");
        }
    }
    std::optional<gateway::ExecutableIdentity> liveClaudeId = liveC.pinned;
    if (!liveClaudeId.has_value() && !liveC.candidates.empty())
    {
        liveClaudeId = liveC.candidates.front().identity;
    }
    if (liveClaudeId.has_value())
    {
        adapters::InvocationRequest req;
        req.cli = gateway::Cli::ClaudeCode;
        req.executablePath = liveClaudeId->canonicalPath;
        req.expectedSha256 = liveClaudeId->sha256;
        req.projectRoot = projDir.wstring();
        req.executionDirectory = projDir.wstring();
        req.projectId = projectId;
        req.prompt = "Reply with one word: READY";
        req.wallClock = std::chrono::milliseconds(120000);
        auto res = adapters::InvokeHeadlessTurn(req);
        std::cout << "  NOTE live-Claude headless invoke ok=" << (res.ok ? 1 : 0)
                  << " elapsed=" << res.elapsed.count() << "ms"
                  << " session=" << res.observedSessionRef
                  << " detail=\"" << (res.ok ? res.responseText : res.errorMessage) << "\"\n";
        if (requireLiveAllThree)
        {
            Require(res.ok && !res.responseText.empty() && !res.observedSessionRef.empty(),
                "Live Claude headless turn must succeed with response text and session ID");
            req.sessionRef = res.observedSessionRef;
            req.prompt = "Reply with one word: RESUMED";
            auto res2 = adapters::InvokeHeadlessTurn(req);
            std::cout << "  NOTE live-Claude headless resume ok=" << (res2.ok ? 1 : 0)
                      << " elapsed=" << res2.elapsed.count() << "ms"
                      << " session=" << res2.observedSessionRef
                      << " detail=\"" << (res2.ok ? res2.responseText : res2.errorMessage) << "\"\n";
            Require(res2.ok && !res2.responseText.empty() && res2.observedSessionRef == res.observedSessionRef,
                "Live Claude headless resume must retain the same project session ID");
        }
    }

    std::array<std::optional<gateway::Detection>, gateway::kCliCount> liveDets = { liveH, liveK, liveC };
    // The admission contract is conditional on what was observed, not on what
    // this machine happens to have installed: Start succeeds exactly when all
    // three CLIs are pinned, selected and READY, and refuses naming a blocker
    // otherwise. Asserting !ok unconditionally would encode this machine's
    // current CLI state as a product requirement and fail on a fully equipped one.
    auto const liveAdmissible = [](std::optional<gateway::Detection> const& det)
    {
        return det.has_value() && det->pinned.has_value() && !det->requiresSelection &&
            det->readiness == gateway::Readiness::Ready;
    };
    bool const allLiveAdmissible = liveAdmissible(liveDets[0]) && liveAdmissible(liveDets[1]) &&
        liveAdmissible(liveDets[2]);
    auto const liveStart = orchRestarted.ExplicitStart(projectId, liveDets);
    if (allLiveAdmissible)
    {
        Require(liveStart.ok, "Start must succeed when all three live CLIs are pinned, selected and READY");
        orchRestarted.ExplicitStop(projectId);
    }
    else
    {
        Require(!liveStart.ok, "Start must refuse when any live CLI is not pinned, selected and READY");
        Require(!liveStart.failureReasonEn.empty(), "A refused Start names its blocker");
    }
    std::cout << "  T-7 Live machine CLI D-11 admission gate ... PASS ("
              << (liveStart.ok ? liveStart.summaryEn : liveStart.failureReasonEn) << ")\n";

    if (requireLiveAllThree)
    {
        Require(liveHermesId.has_value() && liveK.pinned.has_value() && liveClaudeId.has_value(),
            "All three real machine CLI executables must be present for T-8 live E2E turn");

        // Use the same store instance (declared at line 236); orchRestarted is already bound to it.
        fs::path const liveWorkspace = root / L"live_workspace";
        fs::create_directories(liveWorkspace);
        std::string const liveProjId = store.BindProject(
            "live-e2e", Utf8(liveWorkspace.wstring()), Utf8(liveWorkspace.wstring()), "LIVE-VOL");

        // Pin each CLI identity durably, then re-detect against the pinned path.
        auto pinH = PinCliAndDetect(store, gateway::Cli::Hermes,     *liveHermesId);
        auto pinK = PinCliAndDetect(store, gateway::Cli::KiloCode,   *liveK.pinned);
        auto pinC = PinCliAndDetect(store, gateway::Cli::ClaudeCode, *liveClaudeId);
        Require(pinH.readiness == gateway::Readiness::Ready &&
                pinK.readiness == gateway::Readiness::Ready &&
                pinC.readiness == gateway::Readiness::Ready,
            "All three pinned real CLIs must probe READY for T-8");

        std::array<std::optional<gateway::Detection>, gateway::kCliCount> pinnedDets = { pinH, pinK, pinC };
        auto sLive = orchRestarted.ExplicitStart(liveProjId, pinnedDets);
        Require(sLive.ok, "ExplicitStart with 3 real pinned CLIs must succeed for T-8");

        auto cLive = PersistUserMessage(store, liveProjId, "sub-live-0",
            "In one concise English sentence, state what 2 + 2 equals.");
        auto oLive = orchRestarted.ExecuteTurn(liveProjId, cLive, pinnedDets, std::chrono::milliseconds(180000));
        auto const resps = store.LoadAgentChatResponses(oLive.turn.turnId);
        auto const drafts = store.LoadChatReplyDrafts(oLive.turn.turnId);
        std::cout << "  NOTE T-8 turn state=" << oLive.turn.state
                  << " completed=" << (oLive.completed ? 1 : 0)
                  << " stopped=" << (oLive.stopped ? 1 : 0)
                  << " waitingForStart=" << (oLive.waitingForStart ? 1 : 0)
                  << " blocked=\"" << oLive.blockedReasonEn << "\""
                  << " resps=" << resps.size()
                  << " drafts=" << drafts.size() << "\n";
        for (auto const& r : resps)
        {
            std::cout << "    resp [" << r.cliKey << "] status=" << r.status
                      << " err=\"" << r.errorMessage << "\" body=\"" << r.body << "\"\n";
        }
        for (auto const& d : drafts)
        {
            std::cout << "    draft rev=" << d.revisionNum << " writer=" << d.writerCli
                      << " body=\"" << d.body << "\"\n";
            for (auto const& rv : store.LoadChatReplyReviews(d.draftId))
            {
                std::cout << "      review [" << rv.reviewerCli << "] disp=" << rv.disposition
                          << " concerns=\"" << rv.concerns << "\" block=\"" << rv.blockingReason << "\"\n";
            }
        }
        Require(oLive.completed, "Live three-agent Turn 0 must finalize end-to-end");
        Require(oLive.reply.has_value(), "Live Turn 0 must produce a consolidated reply");
        Require(oLive.reply->writerCli == "hermes", "Live Turn 0 writer must be hermes");
        Require(!oLive.reply->body.empty(), "Live Turn 0 consolidated reply body must be non-empty");

        // Verify durable storage: 3 independent responses and 2 peer reviews.
        Require(resps.size() == 3, "Live Turn 0 must persist all 3 independent agent responses");
        Require(!drafts.empty(), "Live Turn 0 must persist at least one reply draft");
        auto const revs = store.LoadChatReplyReviews(oLive.reply->finalDraftId);
        Require(revs.size() == 2, "Live Turn 0 must persist 2 peer reviews for final draft");
        std::cout << "  T-8 Live 3-CLI Turn 0 (Hermes + Kilo + Claude) ... PASS (writer="
                  << oLive.reply->writerCli << ", ordinal=" << oLive.turn.turnOrdinal
                  << ", reply=\"" << oLive.reply->body << "\")\n";
    }

    // ------------------------------------------------------------------
    // T-10: an UNKNOWN session outcome is reconciled, never re-admitted
    // ------------------------------------------------------------------
    {
        // The unresolved vocabulary is exact: UNKNOWN/PAUSING/STOPPING block
        // re-admission, while a known terminal state and the admitted-not-launched
        // STARTING do not. FAILED is a known outcome and is retryable.
        Require(gateway::IsSessionOutcomeUnresolved(gateway::kSessionStateUnknown) &&
                gateway::IsSessionOutcomeUnresolved("PAUSING") &&
                gateway::IsSessionOutcomeUnresolved("STOPPING") &&
                !gateway::IsSessionOutcomeUnresolved(gateway::kSessionStateFailed) &&
                !gateway::IsSessionOutcomeUnresolved(gateway::kSessionStateStopped) &&
                !gateway::IsSessionOutcomeUnresolved(gateway::kSessionStateStarting),
            "Only UNKNOWN/PAUSING/STOPPING are unresolved session outcomes");

        fs::path const unknownDir = root / L"unknown_probe";
        fs::create_directories(unknownDir);
        // A separate store keeps this case independent of every earlier project's rows.
        Storage unknownStore(root / L"store_unknown.db");
        std::string const unknownProj = unknownStore.BindProject(
            "00000000-0000-4000-8000-000000000301", "unknown_probe", Utf8(unknownDir.wstring()));
        Require(!unknownProj.empty(), "UNKNOWN probe project must bind");

        orchestrator::TurnOrchestrator unknownOrch(unknownStore);
        Require(unknownOrch.EvaluateSwitchObservation(unknownProj) == SwitchObservation::NoAdmittedSessions,
            "A project with no admitted session needs no isolation proof to switch");
        auto const firstStart = unknownOrch.ExplicitStart(unknownProj, detections);
        Require(firstStart.ok, "UNKNOWN probe Start must admit the three sessions");
        Require(unknownOrch.EvaluateSwitchObservation(unknownProj) == SwitchObservation::Unknown,
            "Admitted-not-launched sessions cannot prove isolation, so the switch observation is Unknown");

        // A crash while a session operation was active leaves UNKNOWN after
        // launch reconciliation (Storage::ReconcileSessionsOnLaunch).
        auto rows = unknownStore.LoadAgentSessions(unknownProj);
        Require(rows.size() == 3, "Start records exactly three durable session rows");
        for (auto& r : rows)
        {
            r.state = "BUSY";
            unknownStore.UpsertAgentSession(r);
        }
        orchestrator::TurnOrchestrator restarted(unknownStore);
        Require(restarted.ReconcileOnLaunch() == std::size_t{ 3 }, "Launch reconciliation settles three active rows");
        rows = unknownStore.LoadAgentSessions(unknownProj);
        for (auto const& r : rows)
        {
            Require(r.state == "UNKNOWN",
                "An active session operation across a restart is UNKNOWN, never FAILED or IDLE");
        }

        // The proof that resolves UNKNOWN (observed effect cessation recorded by
        // the owning reconciliation, or Handoff #9) is not available in this
        // slice, so Start must refuse and must preserve the record. Overwriting
        // it with STARTING would erase the only record of the uncertainty.
        auto const refused = restarted.ExplicitStart(unknownProj, detections);
        Require(!refused.ok, "Start must refuse while a prior session outcome is UNKNOWN");
        RequireText(refused.failureReasonEn, "unresolved", "The refusal names the unresolved outcome");
        for (auto const& r : unknownStore.LoadAgentSessions(unknownProj))
        {
            Require(r.state == "UNKNOWN", "A refused Start must not overwrite the UNKNOWN record");
        }
        Require(!restarted.IsProjectStarted(unknownProj), "A refused Start grants no Start permission");
        Require(restarted.EvaluateSwitchObservation(unknownProj) == SwitchObservation::Unknown,
            "UNKNOWN sessions block a project switch until reconciled");

        // A settled terminal record is retryable: a reconciliation that established
        // the outcome records STOPPED, and Start then proceeds. A restart is not
        // that reconciliation, but a recorded settled state is what Start consumes.
        for (auto& r : rows)
        {
            r.state = "STOPPED";
            r.stopHold = true;
            unknownStore.UpsertAgentSession(r);
        }
        auto const retry = restarted.ExplicitStart(unknownProj, detections);
        Require(retry.ok && restarted.IsProjectStarted(unknownProj),
            "Start is admitted from a settled STOPPED record");

        // A started project whose rows are all IDLE and whose workspace root is
        // the bound root proves isolation and supervision, so the switch may
        // proceed. A stop hold or a single UNKNOWN row takes that proof away.
        for (auto& r : unknownStore.LoadAgentSessions(unknownProj))
        {
            r.state = "IDLE";
            r.stopHold = false;
            unknownStore.UpsertAgentSession(r);
        }
        Require(restarted.EvaluateSwitchObservation(unknownProj) == SwitchObservation::IsolatedAndSupervised,
            "All sessions IDLE under this run's Start permission is a supervised, isolated switch");
        {
            auto held = unknownStore.LoadAgentSessions(unknownProj);
            held[0].stopHold = true;
            unknownStore.UpsertAgentSession(held[0]);
        }
        Require(restarted.EvaluateSwitchObservation(unknownProj) == SwitchObservation::Unknown,
            "A stop hold removes the switch proof");
        {
            auto held = unknownStore.LoadAgentSessions(unknownProj);
            held[1].state = "UNKNOWN";
            unknownStore.UpsertAgentSession(held[1]);
        }
        Require(restarted.EvaluateSwitchObservation(unknownProj) == SwitchObservation::Unknown,
            "One UNKNOWN row is enough to refuse the switch");
        restarted.ExplicitStop(unknownProj);
    }
    std::cout << "  T-10 UNKNOWN session outcome is preserved and never re-admitted ... PASS\n";

    // ------------------------------------------------------------------
    // T-11: CB-06 epoch/version conflation. ProjectRecord.version is the
    // selector / optimistic-concurrency guard; it advances on every save
    // (draft, close, rebind). Only approvedEpoch is the authoritative project
    // epoch. Every epoch-bearing turn record must bind to approvedEpoch.
    // ------------------------------------------------------------------
    {
        // (a) The context digest carries a literal "approved_epoch" key. A
        // version-only bump must not change it; a real epoch advance must.
        ProjectRecord p;
        p.id = "digest-epoch-project";
        p.displayName = "digest epoch probe";
        p.canonicalPath = Utf8(projDir.wstring());
        p.version = 1;
        p.approvedEpoch = 7;
        Contribution c;
        c.submissionId = "digest-epoch-sub";
        c.body = "An ordinary English contribution for the digest probe.";
        auto const d1 = orchestrator::TurnOrchestrator::ComputeTurnContextDigest(p, c);

        ProjectRecord versionBumped = p;
        versionBumped.version = 41; // same epoch, many unrelated saves in between
        auto const d2 = orchestrator::TurnOrchestrator::ComputeTurnContextDigest(versionBumped, c);
        Require(d1 == d2,
            "A version/selector guard bump alone must not change the approved-epoch context digest");

        ProjectRecord epochAdvanced = p;
        epochAdvanced.approvedEpoch = 8; // same version, real epoch advance
        auto const d3 = orchestrator::TurnOrchestrator::ComputeTurnContextDigest(epochAdvanced, c);
        Require(d1 != d3,
            "An authoritative approved-epoch advance must change the context digest");
        std::cout << "  T-11a Context digest binds approvedEpoch, not version ... PASS\n";
    }

    {
        fs::path const epochDir = root / L"epoch_probe";
        fs::create_directories(epochDir);
        Storage epochStore(root / L"store_epoch.db");
        std::string const epochProj = epochStore.BindProject(
            "00000000-0000-4000-8000-000000000401", "epoch_probe", Utf8(epochDir.wstring()));
        Require(!epochProj.empty(), "epoch probe project must bind");
        orchestrator::TurnOrchestrator epochOrch(epochStore);

        // Authoritative epoch 5, selector/version guard 1: deliberately distinct
        // so a conflation cannot pass by coincidence.
        epochStore.SetProjectApprovedEpoch(epochProj, 5);
        auto const p0 = epochStore.Project(epochProj);
        Require(p0.has_value(), "epoch probe project must be readable");
        Require(p0->approvedEpoch == 5 && p0->version == 1,
            "the probe must separate the authoritative epoch from the version guard");

        auto const epStart = epochOrch.ExplicitStart(epochProj, detections);
        Require(epStart.ok, "epoch probe Start must be admitted");
        for (auto const& s : epochStore.LoadAgentSessions(epochProj))
        {
            Require(s.approvedEpoch == p0->approvedEpoch,
                "A session must inherit the authoritative approved epoch, not the selector version");
        }

        // Re-asserting the same epoch advances only the version guard (every
        // project save does this) while the authoritative epoch stays put.
        epochStore.SetProjectApprovedEpoch(epochProj, 5);
        auto const p1 = epochStore.Project(epochProj);
        Require(p1.has_value() && p1->version > p0->version,
            "a project save must advance the version guard");
        Require(p1->approvedEpoch == p0->approvedEpoch,
            "a version-only bump must leave the authoritative epoch unchanged");

        // A version-only bump is not an epoch change: revalidation keys on the
        // authoritative epoch and must keep the already-admitted sessions.
        auto const epReval = epochOrch.RevalidateProjectSessions(epochProj, detections);
        Require(epReval.valid,
            "A version-only bump must not revoke session permission: it is not an epoch change");
        Require(epochOrch.IsProjectStarted(epochProj),
            "A version-only bump must leave the project started");

        // A real epoch advance still invalidates sessions admitted under the
        // old epoch, so the epoch guard is preserved rather than removed.
        epochStore.SetProjectApprovedEpoch(epochProj, 6);
        auto const epStale = epochOrch.RevalidateProjectSessions(epochProj, detections);
        Require(!epStale.valid,
            "An authoritative epoch advance must invalidate sessions admitted at the old epoch");
        std::cout << "  T-11b Session revalidation keys on approvedEpoch, not version ... PASS\n";
    }

    {
        fs::path const turnEpochDir = root / L"turn_epoch_probe";
        fs::create_directories(turnEpochDir);
        Storage turnEpochStore(root / L"store_turn_epoch.db");
        std::string const teProj = turnEpochStore.BindProject(
            "00000000-0000-4000-8000-000000000402", "turn_epoch_probe", Utf8(turnEpochDir.wstring()));
        Require(!teProj.empty(), "turn epoch probe project must bind");
        // Epoch 9, version 1: the two values are deliberately distinct so a
        // conflation cannot pass by coincidence.
        turnEpochStore.SetProjectApprovedEpoch(teProj, 9);
        auto const teProject = turnEpochStore.Project(teProj);
        Require(teProject.has_value(), "turn epoch probe project must be readable");
        Require(teProject->version != static_cast<int>(teProject->approvedEpoch),
            "the probe must separate the version guard from the authoritative epoch");

        Contribution teContribution = PersistUserMessage(turnEpochStore, teProj,
            "00000000-0000-4000-8000-000000000412", "A contribution for the turn epoch probe.");
        orchestrator::TurnOrchestrator teOrch(turnEpochStore);
        auto const turn = teOrch.TryAllocateTurnForContribution(teProj, teContribution);
        Require(turn.has_value(), "a reply-eligible contribution must allocate a turn");
        Require(turn->approvedEpoch == teProject->approvedEpoch,
            "A chat turn must record the authoritative approved epoch, not the selector version");
        Require(turn->contextDigest ==
                    orchestrator::TurnOrchestrator::ComputeTurnContextDigest(*teProject, teContribution),
            "A chat turn's context digest must bind to the authoritative approved epoch");
        std::cout << "  T-11c Chat turn binds approvedEpoch, not version ... PASS\n";
    }

    std::cout << "\nALL TURN ORCHESTRATION CHECKS PASSED.\n";
    return 0;
}
catch (std::exception const& e)
{
    std::cerr << "UNHANDLED EXCEPTION: " << e.what() << "\n";
    return 1;
}
