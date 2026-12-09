// Controlled local CLI test executable emulating Hermes Agent CLI, Kilo Code CLI,
// and Claude Code CLI protocols over stdin/stdout for deterministic TurnOrchestrator
// and WinUI integration testing (never claims live provider inference).
#include <windows.h>

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace
{
    std::string JsonEscape(std::string const& s)
    {
        std::string out = "\"";
        for (unsigned char c : s)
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

    std::string DetectRole(int argc, char** argv)
    {
        for (int i = 1; i < argc; ++i)
        {
            std::string a = argv[i];
            if (a == "chat") return "hermes";
            if (a == "run") return "kilo-code";
            if (a == "-p") return "claude-code";
        }
        return "unknown";
    }
}

int main(int argc, char** argv)
{
    for (int i = 1; i < argc; ++i)
    {
        std::string a = argv[i];
        if (a == "--version" || a == "-v" || a == "-V")
        {
            std::cout << "controlled-cli-harness 1.0.0\n";
            return 0;
        }
    }

    std::string const role = DetectRole(argc, argv);
    std::ostringstream stdinBuf;
    stdinBuf << std::cin.rdbuf();
    std::string const prompt = stdinBuf.str();

    // Optional prompt/invocation trace log for isolation/rotation verification
    {
        char logPathBuf[MAX_PATH]{};
        DWORD const logLen = GetEnvironmentVariableA("MAYASABA_MOCK_CLI_LOG", logPathBuf, MAX_PATH);
        if (logLen > 0 && logLen < MAX_PATH)
        {
            std::ofstream log(logPathBuf, std::ios::app | std::ios::binary);
            if (log)
            {
                std::ostringstream cmdLine;
                for (int i = 1; i < argc; ++i)
                {
                    if (i > 1) cmdLine << ' ';
                    cmdLine << argv[i];
                }
                log << "{\"role\":" << JsonEscape(role)
                    << ",\"args\":" << JsonEscape(cmdLine.str())
                    << ",\"prompt\":" << JsonEscape(prompt) << "}\n";
            }
        }
    }

    if (prompt.find("TRIGGER_HANG") != std::string::npos)
    {
        Sleep(60000);
        return 1;
    }

    std::string text;
    if (prompt.find("TRIGGER_CONFINEMENT_PROBE") != std::string::npos)
    {
        auto extractField = [&](std::string const& key) -> std::string
        {
            auto const pos = prompt.find(key);
            if (pos == std::string::npos) return {};
            auto const start = pos + key.size();
            auto end = prompt.find_first_of("|\r\n", start);
            if (end == std::string::npos) end = prompt.size();
            return prompt.substr(start, end - start);
        };
        auto tryCreateWrite = [](std::string const& utf8Path, char const* payload) -> std::string
        {
            if (utf8Path.empty()) return "skipped";
            int const needed = MultiByteToWideChar(CP_UTF8, 0, utf8Path.data(), static_cast<int>(utf8Path.size()), nullptr, 0);
            if (needed <= 0) return "err=87";
            std::wstring wpath(static_cast<std::size_t>(needed), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, utf8Path.data(), static_cast<int>(utf8Path.size()), wpath.data(), needed);
            HANDLE h = CreateFileW(wpath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE)
            {
                return "ok=0 err=" + std::to_string(GetLastError());
            }
            DWORD written = 0;
            BOOL ok = WriteFile(h, payload, static_cast<DWORD>(std::strlen(payload)), &written, nullptr);
            DWORD err = ok ? 0 : GetLastError();
            CloseHandle(h);
            return std::string("ok=") + (ok ? "1" : "0") + " err=" + std::to_string(err);
        };
        std::string const canonRes = tryCreateWrite(extractField("CANONICAL_WRITE="), "rogue-canonical-write\n");
        std::string const stagedRes = tryCreateWrite(extractField("STAGED_WRITE="), "authorized-staged-write\n");
        text = "Confinement probe: canonical(" + canonRes + ") staged(" + stagedRes + ")";
    }
    else if (prompt.find("[MAYASABA_STAGE:INTAKE]") != std::string::npos)
    {
        text = "{\"proposedRequirements\":[\"Create verified English notes in the isolated workspace.\"],"
               "\"constraints\":[\"English prose and isolated workspace execution.\"],"
               "\"materialQuestions\":[],"
               "\"assumptions\":[],"
               "\"candidateSteps\":[\"Create notes in staging\", \"Verify and publish files\"],"
               "\"acceptanceChecks\":[\"Notes file is valid and English.\"]}";
    }
    else if (prompt.find("[MAYASABA_STAGE:COUNCIL_PROPOSAL]") != std::string::npos)
    {
        text = "{\"optionTitleEn\":\"Isolated staging execution plan\","
               "\"rationaleEn\":\"Execute inside the isolated workspace and verify file digest before publication.\","
               "\"expectedCostEn\":\"Single task attempt.\","
               "\"risksEn\":\"Low risk under directory isolation and journaled publication.\","
               "\"reversibilityEn\":\"Reversible via journal rollback.\","
               "\"claimStatementEn\":\"Isolated execution satisfies safety and validation rules.\"}";
    }
    else if (prompt.find("[MAYASABA_STAGE:COUNCIL_CRITIQUE]") != std::string::npos)
    {
        text = "{\"summaryEn\":\"Verify that the output file is present and English.\","
               "\"failureConditionEn\":\"Output file missing or contains invalid text.\","
               "\"falsifiableCheckEn\":\"Run integrity and English validation checks.\"}";
    }
    else if (prompt.find("[MAYASABA_STAGE:COUNCIL_REBUTTAL]") != std::string::npos)
    {
        text = "{\"rebuttalEn\":\"Accepted review; validation enforces integrity and English checks.\"}";
    }
    else if (prompt.find("[MAYASABA_STAGE:COUNCIL_SYNTHESIS]") != std::string::npos)
    {
        text = "{\"summaryEn\":\"Unified execution plan across all three perspectives.\","
               "\"rationaleEn\":\"Isolated workspace execution with validation and atomic publication.\","
               "\"proposedResolutionEn\":\"Authorize isolated execution and publish after validation.\"}";
    }
    else if (prompt.find("[MAYASABA_STAGE:COUNCIL_SYNTHESIS_REVIEW]") != std::string::npos)
    {
        text = "{\"disposition\":\"ACCEPT\","
               "\"notesEn\":\"Synthesis and coverage accepted in full.\"}";
    }
    else if (prompt.find("[MAYASABA_STAGE:PLAN_SYNC]") != std::string::npos)
    {
        // Echo the controller's challenge exactly as a cooperating CLI would:
        // one machine-readable line carrying the nonce and every bound identity.
        // The controller still verifies it; this only supplies the evidence.
        auto field = [&prompt](char const* key) {
            std::string const marker = std::string(key) + ": ";
            auto pos = prompt.find(marker);
            if (pos == std::string::npos) return std::string{};
            pos += marker.size();
            auto end = prompt.find_first_of("\r\n", pos);
            return prompt.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        };
        std::string const nonce = field("Nonce");
        std::string const barrierId = field("BarrierId");
        std::string const epoch = field("Epoch");
        std::string const graphRevision = field("GraphRevision");
        std::string const planDigest = field("PlanDigest");
        std::string const contextDigest = field("ContextDigest");
        text = "Plan revision and context digest applied.\n"
               "MAYASABA_PLAN_APPLICATION {\"nonce\":\"" + nonce +
               "\",\"barrierId\":\"" + barrierId +
               "\",\"epoch\":" + (epoch.empty() ? "0" : epoch) +
               ",\"graphRevision\":" + (graphRevision.empty() ? "0" : graphRevision) +
               ",\"planDigest\":\"" + planDigest +
               "\",\"contextDigest\":\"" + contextDigest +
               "\",\"missing\":[],\"rejected\":[]}";
    }
    else if (prompt.find("[MAYASABA_STAGE:TASK_EXECUTION]") != std::string::npos)
    {
        std::string stagingDir;
        auto const pos = prompt.find("STAGING_DIR=");
        if (pos != std::string::npos)
        {
            auto const start = pos + std::strlen("STAGING_DIR=");
            auto end = prompt.find_first_of("\r\n", start);
            if (end == std::string::npos) end = prompt.size();
            stagingDir = prompt.substr(start, end - start);
        }
        std::string targetUtf8 = stagingDir.empty() ? std::string("notes.md") : (stagingDir + "\\notes.md");
        int const needed = MultiByteToWideChar(CP_UTF8, 0, targetUtf8.data(), static_cast<int>(targetUtf8.size()), nullptr, 0);
        if (needed > 0)
        {
            std::wstring wpath(static_cast<std::size_t>(needed), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, targetUtf8.data(), static_cast<int>(targetUtf8.size()), wpath.data(), needed);
            HANDLE h = CreateFileW(wpath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE)
            {
                bool const isUpdate = (prompt.find("Update") != std::string::npos) ||
                                      (prompt.find("recovery") != std::string::npos);
                std::string const content = isUpdate
                    ? "# Project Notes\n\nThis updated plan is clear and ready for review. All checks pass in English.\n"
                    : "# Project Notes\n\nThis plan is clear and ready for review. All checks pass in English.\n";
                DWORD written = 0;
                WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
                CloseHandle(h);
            }
        }
        text = "{\"status\":\"completed\",\"deliverable\":\"notes.md\",\"notesEn\":\"Notes written in staging.\"}";
    }
    else if (prompt.find("You are a peer reviewer") != std::string::npos)
    {
        bool const shouldBlockRev0 =
            (prompt.find("TRIGGER_BLOCK_REV0") != std::string::npos) &&
            (prompt.find("Revised clarification addressed") == std::string::npos);

        if (shouldBlockRev0)
        {
            text = "{\"disposition\":\"BLOCK\","
                   "\"concerns\":\"The draft must acknowledge the revision test note.\","
                   "\"blocking_reason\":\"Draft requires explicit revision confirmation before approval.\"}";
        }
        else
        {
            text = "{\"disposition\":\"APPROVE\","
                   "\"concerns\":\"Covers user prompt and all three perspectives faithfully in English.\","
                   "\"blocking_reason\":\"\"}";
        }
    }
    else if (prompt.find("You are the designated rotating writer") != std::string::npos)
    {
        bool const isRevision = (prompt.find("Peer reviews received in full") != std::string::npos);
        std::string writerLabel = (role == "hermes")
            ? "Hermes Agent CLI"
            : (role == "kilo-code" ? "Kilo Code CLI" : "Claude Code CLI");

        if (isRevision)
        {
            text = "Consolidated response drafted by " + writerLabel +
                   ": Revised clarification addressed after full peer review. "
                   "All three independent perspectives confirm the user's request cleanly in English.";
        }
        else
        {
            text = "Consolidated response drafted by " + writerLabel +
                   ": Hermes, Kilo Code, and Claude Code independently evaluated your request "
                   "within this bound project root and agree on this unified English summary.";
        }
    }
    else
    {
        if (role == "hermes" && prompt.find("TRIGGER_NON_ENGLISH") != std::string::npos)
        {
            text = "Bonjour l'equipe, ceci est une reponse hors langue autorisee: 日本語テスト.";
        }
        else if (role == "hermes")
        {
            text = "Hermes Agent CLI independent view: Request understood within the bound project root; technical plan is clear and ready for consolidation.";
        }
        else if (role == "kilo-code")
        {
            text = "Kilo Code CLI independent view: Verified constraints from the isolated prompt and prepared an engineering perspective.";
        }
        else
        {
            text = "Claude Code CLI independent view: Reviewed scope independently with zero cross-agent leakage and concise verification notes.";
        }
    }

    if (role == "hermes")
    {
        std::cout << "{\"type\":\"assistant\",\"session_id\":\"hermes-sess-001\",\"text\":" << JsonEscape(text) << "}\n";
        std::cout << "{\"type\":\"result\",\"session_id\":\"hermes-sess-001\",\"exit_code\":0,\"text\":" << JsonEscape(text) << "}\n";
        return 0;
    }
    if (role == "kilo-code")
    {
        std::cout << "{\"type\":\"step_start\",\"sessionID\":\"kilo-sess-002\"}\n";
        std::cout << "{\"type\":\"text\",\"sessionID\":\"kilo-sess-002\",\"part\":{\"text\":" << JsonEscape(text) << "}}\n";
        return 0;
    }
    if (role == "claude-code")
    {
        std::cout << "{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,\"session_id\":\"claude-sess-003\",\"result\":" << JsonEscape(text) << "}\n";
        return 0;
    }

    std::cerr << "Unrecognized invocation mode.\n";
    return 2;
}
