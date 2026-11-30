// Controlled local CLI test executable emulating Hermes Agent CLI, Kilo Code CLI,
// and Claude Code CLI protocols over stdin/stdout for deterministic TurnOrchestrator
// and WinUI integration testing (never claims live provider inference).
#include <windows.h>

#include <cstdlib>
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
    if (prompt.find("You are a peer reviewer") != std::string::npos)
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
