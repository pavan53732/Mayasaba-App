#include "CliAdapters.h"
#include "PolicyEngine.h"
#include "Sha256Hex.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <variant>
#include <vector>

namespace mayasaba::adapters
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

        std::string TrimUtf8(std::string value)
        {
            auto const notSpace = [](unsigned char c) { return c != ' ' && c != '\t' && c != '\r' && c != '\n'; };
            auto const first = std::find_if(value.begin(), value.end(), notSpace);
            auto const last = std::find_if(value.rbegin(), value.rend(), notSpace).base();
            if (first >= last) return {};
            return std::string(first, last);
        }

        std::wstring FoldCase(std::wstring value)
        {
            std::transform(value.begin(), value.end(), value.begin(), towlower);
            return value;
        }

        bool IsSupportedProfile(OperationProfile profile) noexcept
        {
            return profile == OperationProfile::ChatReadOnly ||
                   profile == OperationProfile::RepoDiscoveryReadOnly ||
                   profile == OperationProfile::WorkspaceWrite;
        }

        bool ContainsForbiddenSwitch(std::wstring const& args)
        {
            std::wstring const lower = FoldCase(args);
            for (wchar_t const* bad : {
                L"--yolo",
                L"--auto",
                L"--dangerously-skip-permissions",
                L"--allow-dangerously-skip-permissions",
                L"--provider",
                L"--model",
                L" -m ",
                L"--api-key",
                L"--base-url"
            })
            {
                if (lower.find(bad) != std::wstring::npos) return true;
            }
            return false;
        }

        bool IsSafeSessionToken(std::string const& s)
        {
            if (s.empty() || s.size() > 128) return false;
            return std::all_of(s.begin(), s.end(), [](unsigned char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '-' || c == '_';
            });
        }

        // Bounded recursive JSON value parser for parsing native CLI stdout events.
        struct JsonValue;
        using JsonObject = std::map<std::string, JsonValue>;
        using JsonArray = std::vector<JsonValue>;
        struct JsonValue
        {
            std::variant<std::nullptr_t, bool, double, std::string, JsonArray, JsonObject> data;

            bool IsObject() const { return std::holds_alternative<JsonObject>(data); }
            bool IsString() const { return std::holds_alternative<std::string>(data); }
            bool IsBool() const { return std::holds_alternative<bool>(data); }
            bool IsNumber() const { return std::holds_alternative<double>(data); }
            bool IsArray() const { return std::holds_alternative<JsonArray>(data); }

            JsonValue const* Get(std::string const& key) const
            {
                if (!IsObject()) return nullptr;
                auto const& obj = std::get<JsonObject>(data);
                auto const it = obj.find(key);
                return it == obj.end() ? nullptr : &it->second;
            }

            std::string AsString(std::string const& def = {}) const
            {
                return IsString() ? std::get<std::string>(data) : def;
            }

            bool AsBool(bool def = false) const
            {
                return IsBool() ? std::get<bool>(data) : def;
            }

            double AsNumber(double def = 0.0) const
            {
                return IsNumber() ? std::get<double>(data) : def;
            }
        };

        class JsonParser
        {
        public:
            explicit JsonParser(std::string_view src) : src_(src) {}

            bool Parse(JsonValue& out)
            {
                SkipWs();
                if (!ParseValue(out, 0)) return false;
                SkipWs();
                return pos_ == src_.size();
            }

        private:
            std::string_view src_;
            std::size_t pos_{ 0 };

            void SkipWs()
            {
                while (pos_ < src_.size())
                {
                    char const c = src_[pos_];
                    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos_;
                    else break;
                }
            }

            bool ParseValue(JsonValue& out, int depth)
            {
                if (depth > 32) return false;
                SkipWs();
                if (pos_ >= src_.size()) return false;
                char const c = src_[pos_];
                if (c == '{') return ParseObject(out, depth + 1);
                if (c == '[') return ParseArray(out, depth + 1);
                if (c == '"')
                {
                    std::string s;
                    if (!ParseString(s)) return false;
                    out.data = std::move(s);
                    return true;
                }
                if (c == 't' && src_.substr(pos_, 4) == "true") { pos_ += 4; out.data = true; return true; }
                if (c == 'f' && src_.substr(pos_, 5) == "false") { pos_ += 5; out.data = false; return true; }
                if (c == 'n' && src_.substr(pos_, 4) == "null") { pos_ += 4; out.data = nullptr; return true; }
                if (c == '-' || (c >= '0' && c <= '9')) return ParseNumber(out);
                return false;
            }

            bool ParseString(std::string& out)
            {
                if (pos_ >= src_.size() || src_[pos_] != '"') return false;
                ++pos_;
                out.clear();
                while (pos_ < src_.size())
                {
                    char const c = src_[pos_++];
                    if (c == '"') return true;
                    if (c == '\\')
                    {
                        if (pos_ >= src_.size()) return false;
                        char const esc = src_[pos_++];
                        switch (esc)
                        {
                        case '"': out.push_back('"'); break;
                        case '\\': out.push_back('\\'); break;
                        case '/': out.push_back('/'); break;
                        case 'b': out.push_back('\b'); break;
                        case 'f': out.push_back('\f'); break;
                        case 'n': out.push_back('\n'); break;
                        case 'r': out.push_back('\r'); break;
                        case 't': out.push_back('\t'); break;
                        case 'u':
                        {
                            if (pos_ + 4 > src_.size()) return false;
                            unsigned int cp = 0;
                            for (int k = 0; k < 4; ++k)
                            {
                                char h = src_[pos_++];
                                cp <<= 4;
                                if (h >= '0' && h <= '9') cp |= static_cast<unsigned int>(h - '0');
                                else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned int>(h - 'a' + 10);
                                else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned int>(h - 'A' + 10);
                                else return false;
                            }
                            if (cp < 0x80) out.push_back(static_cast<char>(cp));
                            else if (cp < 0x800)
                            {
                                out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                            }
                            else
                            {
                                out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                            }
                            break;
                        }
                        default: return false;
                        }
                    }
                    else
                    {
                        out.push_back(c);
                    }
                }
                return false;
            }

            bool ParseNumber(JsonValue& out)
            {
                std::size_t const start = pos_;
                if (src_[pos_] == '-') ++pos_;
                while (pos_ < src_.size() && ((src_[pos_] >= '0' && src_[pos_] <= '9') ||
                       src_[pos_] == '.' || src_[pos_] == 'e' || src_[pos_] == 'E' ||
                       src_[pos_] == '+' || src_[pos_] == '-'))
                {
                    ++pos_;
                }
                try
                {
                    out.data = std::stod(std::string(src_.substr(start, pos_ - start)));
                    return true;
                }
                catch (...) { return false; }
            }

            bool ParseObject(JsonValue& out, int depth)
            {
                ++pos_; // skip '{'
                JsonObject obj;
                SkipWs();
                if (pos_ < src_.size() && src_[pos_] == '}') { ++pos_; out.data = std::move(obj); return true; }
                for (;;)
                {
                    SkipWs();
                    std::string key;
                    if (!ParseString(key)) return false;
                    SkipWs();
                    if (pos_ >= src_.size() || src_[pos_] != ':') return false;
                    ++pos_;
                    JsonValue val;
                    if (!ParseValue(val, depth)) return false;
                    obj[std::move(key)] = std::move(val);
                    SkipWs();
                    if (pos_ >= src_.size()) return false;
                    if (src_[pos_] == '}') { ++pos_; out.data = std::move(obj); return true; }
                    if (src_[pos_] != ',') return false;
                    ++pos_;
                }
            }

            bool ParseArray(JsonValue& out, int depth)
            {
                ++pos_; // skip '['
                JsonArray arr;
                SkipWs();
                if (pos_ < src_.size() && src_[pos_] == ']') { ++pos_; out.data = std::move(arr); return true; }
                for (;;)
                {
                    JsonValue val;
                    if (!ParseValue(val, depth)) return false;
                    arr.push_back(std::move(val));
                    SkipWs();
                    if (pos_ >= src_.size()) return false;
                    if (src_[pos_] == ']') { ++pos_; out.data = std::move(arr); return true; }
                    if (src_[pos_] != ',') return false;
                    ++pos_;
                }
            }
        };

        std::string ComputeFileSha256(std::wstring const& path)
        {
            std::ifstream f(path, std::ios::binary);
            if (!f) return {};
            std::string bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            return mayasaba::Sha256Hex(bytes).value_or(std::string{});
        }

        // The CLI records carry a millisecond epoch timestamp. It is converted
        // to UTC text only for display/attribution; a value outside a sane range
        // yields no timestamp rather than a wrong date.
        std::string UtcFromEpochMilliseconds(double milliseconds)
        {
            if (!(milliseconds > 0.0) || milliseconds > 4102444800000.0) return {}; // before 2100
            std::time_t const seconds = static_cast<std::time_t>(milliseconds / 1000.0);
            std::tm utc{};
#ifdef _WIN32
            if (gmtime_s(&utc, &seconds) != 0) return {};
#else
            if (gmtime_r(&seconds, &utc) == nullptr) return {};
#endif
            char buffer[32]{};
            if (std::strftime(buffer, sizeof buffer, "%Y-%m-%dT%H:%M:%SZ", &utc) == 0) return {};
            return buffer;
        }

        // A URL or identity is kept only when it is non-empty and within its
        // bound. Truncating one would produce a different value that could never
        // match the citation it is meant to describe, so an over-bound value is
        // dropped and counted instead.
        std::string BoundedIdentity(std::string const& value, std::size_t maxBytes)
        {
            if (value.empty() || value.size() > maxBytes) return {};
            return value;
        }
    }

    NativeWebToolObservation ObserveNativeWebToolProtocol(gateway::Cli cli)
    {
        NativeWebToolObservation observation;
        switch (cli)
        {
        case gateway::Cli::Hermes:
            // Hermes stream-json writes one JSON object per line:
            //   {"type":"system","subtype":"init",...}
            //   {"type":"tool_use","name":...,"tool_call_id":...,"input":{...}}
            //   {"type":"tool_result","name":...,"tool_call_id":...,"output":...}
            //   {"type":"text","text":...}
            //   {"type":"result","session_id":...,"exit_code":...,"text":...}
            // so a web_search or web_extract call and its own result record are
            // both present in the stream the adapter already reads.
            observation.searchEventsExposed = true;
            observation.fetchEventsExposed = true;
            observation.reasonEn =
                "Hermes stream-json emits tool_use and tool_result records for every tool, "
                "including web_search and web_extract, so bounded search and fetch events are "
                "read from its own records.";
            break;
        case gateway::Cli::KiloCode:
            observation.reasonEn =
                "Kilo Code run --format json is parsed for text and errors only; no native "
                "tool-result event shape has been established by a recorded observation, so no "
                "search or fetch event is claimed for it.";
            break;
        case gateway::Cli::ClaudeCode:
            observation.reasonEn =
                "Claude Code is invoked with --output-format json, which emits one final result "
                "object and no per-tool events, and the ChatReadOnly profile passes --tools \"\" "
                "(no tools at all); native web tool activity is not observable in this invocation, "
                "so no search or fetch event is claimed for it.";
            break;
        }
        return observation;
    }

    char const* OperationProfileText(OperationProfile profile) noexcept
    {
        switch (profile)
        {
        case OperationProfile::ChatReadOnly: return "ChatReadOnly";
        case OperationProfile::RepoDiscoveryReadOnly: return "RepoDiscoveryReadOnly";
        case OperationProfile::WorkspaceWrite: return "WorkspaceWrite";
        case OperationProfile::Unsupported: return "Unsupported";
        }
        return "Unknown";
    }

    SessionAdmissionCheck VerifySessionAdmissionAndConfinement(
        gateway::Cli cli,
        std::wstring const& executablePath,
        std::string const& expectedSha256,
        std::wstring const& projectRoot,
        std::wstring const& executionDirectory,
        OperationProfile profile,
        kernel::ConfinementMode confinementMode,
        bool allowNetwork)
    {
        SessionAdmissionCheck result;
        if (!IsSupportedProfile(profile))
        {
            result.reasonEn = "Operation profile '" + std::string(OperationProfileText(profile)) +
                "' is unsupported and refused (fail-closed).";
            return result;
        }
        if (confinementMode == kernel::ConfinementMode::None)
        {
            result.reasonEn = "Unconfined execution (ConfinementMode::None) is forbidden for agent operation profiles (ConfinementUnproven).";
            return result;
        }
        if (!allowNetwork && confinementMode != kernel::ConfinementMode::AppContainer)
        {
            result.reasonEn = "Network denial (allowNetwork=false) requires AppContainer confinement; non-AppContainer token does not prove OS network isolation (ConfinementUnproven).";
            return result;
        }
        if (executablePath.empty())
        {
            result.reasonEn = "No pinned executable path was supplied for this CLI.";
            return result;
        }
        DWORD const attr = GetFileAttributesW(executablePath.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) != 0)
        {
            result.reasonEn = "The pinned CLI executable does not exist on disk.";
            return result;
        }
        if (!expectedSha256.empty())
        {
            std::string const actualSha = ComputeFileSha256(executablePath);
            if (actualSha.empty() || actualSha != expectedSha256)
            {
                result.reasonEn = "The CLI executable changed on disk since its pin; re-probe before starting sessions.";
                return result;
            }
        }

        if (projectRoot.empty())
        {
            result.reasonEn = "Bound project root is required for confined session admission.";
            return result;
        }

        auto const rootSafety = kernel::ValidateExecutionDirectory(projectRoot);
        if (!rootSafety.safe)
        {
            result.reasonEn = WideToUtf8(rootSafety.diagnostic);
            return result;
        }

        kernel::DirectorySafetyCheck dirSafety;
        if (profile == OperationProfile::WorkspaceWrite)
        {
            dirSafety = kernel::ValidateExecutionDirectory(executionDirectory);
            if (!dirSafety.safe)
            {
                result.reasonEn = WideToUtf8(dirSafety.diagnostic);
                return result;
            }
            if (policy::PolicyEngine::IsPathWithinPrefix(dirSafety.canonicalPath, rootSafety.canonicalPath) ||
                policy::PolicyEngine::IsPathWithinPrefix(rootSafety.canonicalPath, dirSafety.canonicalPath))
            {
                result.reasonEn = "WorkspaceWrite refused (ConfinementUnproven): executionDirectory must be an isolated staging directory disjoint from canonical projectRoot.";
                return result;
            }
        }
        else
        {
            dirSafety = kernel::ValidateExecutionDirectory(executionDirectory, projectRoot);
            if (!dirSafety.safe)
            {
                result.reasonEn = WideToUtf8(dirSafety.diagnostic);
                return result;
            }
        }

        policy::OperationProfile polProfile;
        polProfile.profileId = std::string("adapter.") + OperationProfileText(profile);
        polProfile.confinementMode = (confinementMode == kernel::ConfinementMode::AppContainer)
            ? policy::ConfinementMode::AppContainer
            : policy::ConfinementMode::RestrictedLowIntegrity;
        // Admission runs before any process exists, so it has nothing to observe
        // and attaches no confinement proof. Only the kernel's post-creation
        // token verification produces one (see InvokeHeadlessTurn). Validating
        // the request here is not a claim that the mode was applied.
        polProfile.requireOsNetworkIsolation = !allowNetwork;
        polProfile.networkPolicy = allowNetwork ? policy::NetworkPolicy::ApprovedWebToolsOnly : policy::NetworkPolicy::Denied;
        polProfile.allowedActions = {
            policy::MaterialAction::ReadWorkspace,
            policy::MaterialAction::ExecuteCommand
        };
        if (profile == OperationProfile::WorkspaceWrite)
        {
            polProfile.allowedActions.push_back(policy::MaterialAction::WriteWorkspace);
            polProfile.allowedWriteRoots.push_back(dirSafety.canonicalPath);
        }
        auto const confCheck = policy::PolicyEngine::ValidateConfinementRequest(
            polProfile,
            policy::ActorKind::Agent,
            profile == OperationProfile::WorkspaceWrite
                ? policy::MaterialAction::WriteWorkspace
                : policy::MaterialAction::ExecuteCommand);
        if (!confCheck.allowed)
        {
            result.reasonEn = confCheck.messageEn;
            return result;
        }

        std::wstring testArgs;
        std::string testStdin;
        std::string argErr;
        if (!BuildSafeArguments(cli, dirSafety.canonicalPath, "", "admission-check", testArgs, testStdin, argErr, profile))
        {
            result.reasonEn = argErr;
            return result;
        }

        result.admitted = true;
        switch (cli)
        {
        case gateway::Cli::Hermes:
            result.observedCapabilities = std::string(OperationProfileText(profile)) +
                " [" + kernel::ConfinementModeText(confinementMode) + "]" +
                ": chat --in <root> --ignore-rules --oneshot -Q --format stream-json --query-file - (stdin prompt, no --yolo)";
            break;
        case gateway::Cli::KiloCode:
            result.observedCapabilities = std::string(OperationProfileText(profile)) +
                " [" + kernel::ConfinementModeText(confinementMode) + "]" +
                ": run --dir <root> --format json --pure (stdin prompt, no --auto)";
            break;
        case gateway::Cli::ClaudeCode:
            result.observedCapabilities = std::string(OperationProfileText(profile)) +
                " [" + kernel::ConfinementModeText(confinementMode) + "]" +
                ": -p --output-format json --setting-sources user,local (stdin prompt, no bypass)";
            break;
        }
        result.reasonEn =
            "Project-scoped session admission, operation profile, confinement mechanism selection and "
            "directory boundary verified. Applied confinement is observed only by the kernel at launch; "
            "this admission is not proof that an access boundary is effective.";
        return result;
    }

    bool BuildSafeArguments(
        gateway::Cli cli,
        std::wstring const& executionDirectory,
        std::string const& sessionRef,
        std::string const& prompt,
        std::wstring& argsOut,
        std::string& stdinOut,
        std::string& errorOut,
        OperationProfile profile)
    {
        argsOut.clear();
        stdinOut = prompt;
        errorOut.clear();

        if (!IsSupportedProfile(profile))
        {
            errorOut = "Unsupported operation profile '" + std::string(OperationProfileText(profile)) + "' refused (fail-closed).";
            return false;
        }

        if (executionDirectory.empty())
        {
            errorOut = "Execution directory is required for project-scoped CLI invocation.";
            return false;
        }

        auto quoteDir = [](std::wstring const& dir)
        {
            std::wstring out = L"\"";
            for (wchar_t c : dir)
            {
                if (c != L'"') out.push_back(c);
            }
            out.push_back(L'"');
            return out;
        };

        switch (cli)
        {
        case gateway::Cli::Hermes:
            argsOut = L"chat --in " + quoteDir(executionDirectory) +
                      L" --ignore-rules --oneshot -Q --format stream-json --query-file -";
            if (!sessionRef.empty() && IsSafeSessionToken(sessionRef))
            {
                argsOut += L" --resume " + Utf8ToWide(sessionRef);
            }
            break;

        case gateway::Cli::KiloCode:
            argsOut = L"run --dir " + quoteDir(executionDirectory) + L" --format json --pure";
            if (!sessionRef.empty() && IsSafeSessionToken(sessionRef))
            {
                argsOut += L" -s " + Utf8ToWide(sessionRef);
            }
            break;

        case gateway::Cli::ClaudeCode:
            switch (profile)
            {
            case OperationProfile::ChatReadOnly:
                argsOut = L"-p --output-format json --permission-mode plan --tools \"\" --setting-sources user,local";
                break;
            case OperationProfile::RepoDiscoveryReadOnly:
                argsOut = L"-p --output-format json --permission-mode plan --tools \"Read,Glob,Grep\" --setting-sources user,local";
                break;
            case OperationProfile::WorkspaceWrite:
                argsOut = L"-p --output-format json --permission-mode acceptEdits --tools \"Read,Edit,Write,Glob,Grep\" --setting-sources user,local";
                break;
            case OperationProfile::Unsupported:
                errorOut = "Unsupported operation profile refused.";
                return false;
            }
            if (!sessionRef.empty() && IsSafeSessionToken(sessionRef))
            {
                argsOut += L" --resume " + Utf8ToWide(sessionRef);
            }
            break;
        }

        if (ContainsForbiddenSwitch(argsOut))
        {
            argsOut.clear();
            errorOut = "Forbidden approval-bypass or model/provider flag detected in CLI arguments.";
            return false;
        }
        return true;
    }

    InvocationOutcome ParseCliOutput(
        gateway::Cli cli,
        std::string const& stdoutBytes,
        std::string const& stderrBytes,
        std::uint32_t exitCode)
    {
        InvocationOutcome outcome;
        outcome.exitCode = exitCode;
        // Always attached, for every CLI: an empty event list must be accompanied
        // by the precise statement of whether the protocol could have exposed one.
        outcome.nativeWebTools = ObserveNativeWebToolProtocol(cli);

        auto fallbackError = [&]() -> std::string
        {
            std::string err = TrimUtf8(stderrBytes);
            if (err.empty()) err = TrimUtf8(stdoutBytes);
            if (err.size() > 500) err.resize(500);
            if (err.empty()) err = "CLI exited with code " + std::to_string(exitCode) + " without structured JSON output.";
            return err;
        };

        if (cli == gateway::Cli::Hermes)
        {
            bool sawResult = false;
            bool resultError = false;
            std::string accumulatedText;
            std::string streamText;
            // web_search tool_use inputs, keyed by the CLI's own tool-call id, so
            // a snippet event can carry the query that produced it. Bounded: at
            // most one entry per retained event.
            std::map<std::string, std::string> pendingSearchQueries;
            auto appendWebEvent = [&outcome](NativeWebToolEvent event)
            {
                if (outcome.webToolEvents.size() >= kMaxNativeWebToolEvents)
                {
                    ++outcome.nativeWebTools.eventsDroppedAtBound;
                    return;
                }
                outcome.webToolEvents.push_back(std::move(event));
            };
            std::istringstream lines(stdoutBytes);
            std::string line;
            while (std::getline(lines, line))
            {
                std::string const trimmed = TrimUtf8(line);
                if (trimmed.empty() || trimmed.front() != '{') continue;
                JsonValue doc;
                if (!JsonParser(trimmed).Parse(doc) || !doc.IsObject()) continue;

                if (auto const* sid = doc.Get("session_id"))
                {
                    std::string const s = sid->AsString();
                    if (!s.empty()) outcome.observedSessionRef = s;
                }
                std::string const type = doc.Get("type") ? doc.Get("type")->AsString() : "";
                std::string const observedAtUtc =
                    doc.Get("timestamp") ? UtcFromEpochMilliseconds(doc.Get("timestamp")->AsNumber())
                                         : std::string{};
                if (type == "result")
                {
                    sawResult = true;
                    int const resCode = doc.Get("exit_code") ? static_cast<int>(doc.Get("exit_code")->AsNumber(0.0)) : static_cast<int>(exitCode);
                    std::string const errField = doc.Get("error") ? doc.Get("error")->AsString() : "";
                    std::string const txtField = doc.Get("text") ? doc.Get("text")->AsString() : "";
                    if (resCode != 0 || !errField.empty())
                    {
                        resultError = true;
                        outcome.errorMessage = !txtField.empty() ? txtField : errField;
                    }
                    else if (!txtField.empty())
                    {
                        accumulatedText = txtField;
                    }
                }
                else if (type == "text")
                {
                    if (auto const* txt = doc.Get("text"))
                    {
                        streamText += txt->AsString();
                    }
                }
                else if (type == "assistant" || type == "message")
                {
                    if (auto const* txt = doc.Get("text"))
                    {
                        if (!txt->AsString().empty()) accumulatedText = txt->AsString();
                    }
                    else if (auto const* content = doc.Get("content"))
                    {
                        if (!content->AsString().empty()) accumulatedText = content->AsString();
                    }
                }
                else if (type == "tool_use")
                {
                    // Only the tool's own declared input is read. Nothing is
                    // inferred from the model's prose, and only the two native
                    // web tool names this adapter knows are tracked.
                    std::string const name = doc.Get("name") ? doc.Get("name")->AsString() : "";
                    std::string const callId = doc.Get("tool_call_id")
                        ? BoundedIdentity(doc.Get("tool_call_id")->AsString(),
                                          kMaxNativeWebToolResultIdBytes)
                        : std::string{};
                    if (name == "web_search" && !callId.empty() &&
                        pendingSearchQueries.size() < kMaxNativeWebToolEvents)
                    {
                        if (auto const* input = doc.Get("input"))
                        {
                            if (auto const* query = input->Get("query"))
                            {
                                pendingSearchQueries[callId] = BoundedIdentity(
                                    query->AsString(), kMaxNativeWebToolQueryBytes);
                            }
                        }
                    }
                }
                else if (type == "tool_result")
                {
                    std::string const name = doc.Get("name") ? doc.Get("name")->AsString() : "";
                    if (name != "web_search" && name != "web_extract") continue;
                    bool const isError = doc.Get("is_error") && doc.Get("is_error")->AsBool(false);
                    // An errored tool result observed no content. It is a
                    // failure record, not a search or fetch event.
                    if (isError) continue;
                    std::string const callId = doc.Get("tool_call_id")
                        ? BoundedIdentity(doc.Get("tool_call_id")->AsString(),
                                          kMaxNativeWebToolResultIdBytes)
                        : std::string{};
                    std::string const output = doc.Get("output") ? doc.Get("output")->AsString() : "";
                    JsonValue payload;
                    if (output.empty() || !JsonParser(output).Parse(payload) || !payload.IsObject())
                    {
                        // The CLI caps a tool result's text (5000 chars for
                        // Hermes), so a large result can arrive truncated and
                        // unparseable. It yields no event and is counted.
                        ++outcome.nativeWebTools.resultsUnreadable;
                        continue;
                    }
                    if (name == "web_search")
                    {
                        std::string query;
                        if (!callId.empty())
                        {
                            auto const it = pendingSearchQueries.find(callId);
                            if (it != pendingSearchQueries.end()) query = it->second;
                        }
                        auto const* data = payload.Get("data");
                        auto const* web = data ? data->Get("web") : nullptr;
                        if (!web || !web->IsArray())
                        {
                            ++outcome.nativeWebTools.resultsUnreadable;
                            continue;
                        }
                        for (auto const& entry : std::get<JsonArray>(web->data))
                        {
                            auto const* urlValue = entry.Get("url");
                            std::string const url = urlValue
                                ? BoundedIdentity(urlValue->AsString(), kMaxNativeWebToolUrlBytes)
                                : std::string{};
                            if (url.empty())
                            {
                                ++outcome.nativeWebTools.resultsUnreadable;
                                continue;
                            }
                            NativeWebToolEvent event;
                            event.kind = NativeWebToolEventKind::SearchSnippet;
                            event.url = url;
                            event.query = query;
                            event.nativeToolResultId = callId;
                            event.observedAtUtc = observedAtUtc;
                            appendWebEvent(std::move(event));
                        }
                    }
                    else // web_extract: the native fetch/extract result
                    {
                        auto const* results = payload.Get("results");
                        if (!results || !results->IsArray())
                        {
                            ++outcome.nativeWebTools.resultsUnreadable;
                            continue;
                        }
                        for (auto const& entry : std::get<JsonArray>(results->data))
                        {
                            auto const* urlValue = entry.Get("url");
                            std::string const url = urlValue
                                ? BoundedIdentity(urlValue->AsString(), kMaxNativeWebToolUrlBytes)
                                : std::string{};
                            std::string const content = entry.Get("content")
                                ? entry.Get("content")->AsString() : std::string{};
                            std::string const errorText = entry.Get("error")
                                ? entry.Get("error")->AsString() : std::string{};
                            // A failed extraction is not a fetched page.
                            if (!errorText.empty()) continue;
                            if (url.empty() || content.empty())
                            {
                                ++outcome.nativeWebTools.resultsUnreadable;
                                continue;
                            }
                            std::optional<std::string> const digest =
                                mayasaba::Sha256Hex(content);
                            if (!digest)
                            {
                                // No digest means no identity of the bytes that
                                // were retrieved; a URL-only event would invite
                                // a match on the URL alone.
                                ++outcome.nativeWebTools.resultsUnreadable;
                                continue;
                            }
                            NativeWebToolEvent event;
                            event.kind = NativeWebToolEventKind::FetchedPage;
                            event.url = url;
                            event.contentSha256 = *digest;
                            event.contentBytes = content.size();
                            event.nativeToolResultId = callId;
                            event.observedAtUtc = observedAtUtc;
                            appendWebEvent(std::move(event));
                        }
                    }
                }
            }

            if (resultError || exitCode != 0)
            {
                outcome.ok = false;
                if (outcome.errorMessage.empty()) outcome.errorMessage = fallbackError();
                return outcome;
            }
            std::string const clean = TrimUtf8(accumulatedText.empty() ? streamText : accumulatedText);
            if (!clean.empty() && sawResult)
            {
                outcome.ok = true;
                outcome.responseText = clean;
                return outcome;
            }
            if (!clean.empty())
            {
                outcome.ok = true;
                outcome.responseText = clean;
                return outcome;
            }
            outcome.ok = false;
            outcome.errorMessage = fallbackError();
            return outcome;
        }

        if (cli == gateway::Cli::KiloCode)
        {
            std::string accumulatedText;
            std::string lastError;
            std::istringstream lines(stdoutBytes);
            std::string line;
            while (std::getline(lines, line))
            {
                std::string const trimmed = TrimUtf8(line);
                if (trimmed.empty() || trimmed.front() != '{') continue;
                JsonValue doc;
                if (!JsonParser(trimmed).Parse(doc) || !doc.IsObject()) continue;

                if (auto const* sid = doc.Get("sessionID"))
                {
                    std::string const s = sid->AsString();
                    if (!s.empty()) outcome.observedSessionRef = s;
                }
                std::string const type = doc.Get("type") ? doc.Get("type")->AsString() : "";
                if (type == "error")
                {
                    if (auto const* errObj = doc.Get("error"))
                    {
                        if (auto const* dataObj = errObj->Get("data"))
                        {
                            if (auto const* msg = dataObj->Get("message")) lastError = msg->AsString();
                        }
                        if (lastError.empty())
                        {
                            if (auto const* msg = errObj->Get("message")) lastError = msg->AsString();
                        }
                    }
                }
                else if (type == "text")
                {
                    std::string chunk;
                    if (auto const* part = doc.Get("part"))
                    {
                        if (auto const* txt = part->Get("text")) chunk = txt->AsString();
                    }
                    if (chunk.empty())
                    {
                        if (auto const* txt = doc.Get("text")) chunk = txt->AsString();
                    }
                    if (!chunk.empty()) accumulatedText += chunk;
                }
            }

            if (!lastError.empty() || exitCode != 0)
            {
                outcome.ok = false;
                outcome.errorMessage = !lastError.empty() ? lastError : fallbackError();
                return outcome;
            }
            std::string const clean = TrimUtf8(accumulatedText);
            if (!clean.empty())
            {
                outcome.ok = true;
                outcome.responseText = clean;
                return outcome;
            }
            outcome.ok = false;
            outcome.errorMessage = fallbackError();
            return outcome;
        }

        // Claude Code CLI (`--output-format json`)
        {
            std::istringstream lines(stdoutBytes);
            std::string line;
            bool parsedDoc = false;
            while (std::getline(lines, line))
            {
                std::string const trimmed = TrimUtf8(line);
                if (trimmed.empty() || trimmed.front() != '{') continue;
                JsonValue doc;
                if (!JsonParser(trimmed).Parse(doc) || !doc.IsObject()) continue;
                parsedDoc = true;

                if (auto const* sid = doc.Get("session_id"))
                {
                    std::string const s = sid->AsString();
                    if (!s.empty()) outcome.observedSessionRef = s;
                }
                bool const isErr = doc.Get("is_error") && doc.Get("is_error")->AsBool(false);
                std::string const resText = doc.Get("result") ? doc.Get("result")->AsString() : "";
                if (isErr || exitCode != 0)
                {
                    outcome.ok = false;
                    outcome.errorMessage = !resText.empty() ? resText : fallbackError();
                    return outcome;
                }
                std::string const clean = TrimUtf8(resText);
                if (!clean.empty())
                {
                    outcome.ok = true;
                    outcome.responseText = clean;
                    return outcome;
                }
            }
            // Also try parsing whole stdout if multi-line formatted JSON
            if (!parsedDoc)
            {
                std::string const whole = TrimUtf8(stdoutBytes);
                JsonValue doc;
                if (!whole.empty() && whole.front() == '{' && JsonParser(whole).Parse(doc) && doc.IsObject())
                {
                    if (auto const* sid = doc.Get("session_id")) outcome.observedSessionRef = sid->AsString();
                    bool const isErr = doc.Get("is_error") && doc.Get("is_error")->AsBool(false);
                    std::string const resText = doc.Get("result") ? doc.Get("result")->AsString() : "";
                    if (!isErr && exitCode == 0 && !TrimUtf8(resText).empty())
                    {
                        outcome.ok = true;
                        outcome.responseText = TrimUtf8(resText);
                        return outcome;
                    }
                    outcome.ok = false;
                    outcome.errorMessage = !resText.empty() ? resText : fallbackError();
                    return outcome;
                }
            }
            outcome.ok = false;
            outcome.errorMessage = fallbackError();
            return outcome;
        }
    }

    namespace
    {
        constexpr std::string_view kPlanApplicationSentinel = "MAYASABA_PLAN_APPLICATION";

        bool IsSentinelLine(std::string_view line)
        {
            if (line.size() < kPlanApplicationSentinel.size()) return false;
            if (line.substr(0, kPlanApplicationSentinel.size()) != kPlanApplicationSentinel) return false;
            return line.size() == kPlanApplicationSentinel.size() ||
                   line[kPlanApplicationSentinel.size()] == ' ' ||
                   line[kPlanApplicationSentinel.size()] == '\t';
        }

        // Strict parser for exactly the registered sentinel object. It is
        // deliberately self-contained rather than built on a general JSON
        // library: it rejects duplicate keys, unknown keys, wrong types,
        // non-canonical integers and trailing content, and it never coerces a
        // value it did not read.
        class SentinelPayloadParser
        {
        public:
            explicit SentinelPayloadParser(std::string_view text) : text_(text) {}

            bool Parse(PlanApplicationSentinel& out, std::string& error)
            {
                SkipWs();
                if (!Consume('{')) return Fail(error, "the payload is not a JSON object");
                std::set<std::string> seen;
                SkipWs();
                if (Peek() == '}') return Fail(error, "the payload is empty");
                for (;;)
                {
                    SkipWs();
                    std::string key;
                    if (!ReadString(key)) return Fail(error, "a key is not a valid JSON string");
                    if (!seen.insert(key).second) return Fail(error, "duplicate key '" + key + "'");
                    SkipWs();
                    if (!Consume(':')) return Fail(error, "missing ':' after key '" + key + "'");
                    SkipWs();

                    bool fieldOk = false;
                    if (key == "nonce") fieldOk = ReadString(out.nonce);
                    else if (key == "barrierId") fieldOk = ReadString(out.barrierId);
                    else if (key == "epoch") fieldOk = ReadUnsigned(out.epoch);
                    else if (key == "graphRevision") fieldOk = ReadUnsigned(out.graphRevision);
                    else if (key == "planDigest") fieldOk = ReadString(out.planDigest);
                    else if (key == "contextDigest") fieldOk = ReadString(out.contextDigest);
                    else if (key == "missing") fieldOk = ReadStringArray(out.missing);
                    else if (key == "rejected") fieldOk = ReadStringArray(out.rejected);
                    else return Fail(error, "unexpected key '" + key + "'");
                    if (!fieldOk) return Fail(error, "field '" + key + "' has the wrong type");

                    SkipWs();
                    if (Consume(',')) continue;
                    if (Consume('}')) break;
                    return Fail(error, "expected ',' or '}'");
                }
                SkipWs();
                if (pos_ != text_.size()) return Fail(error, "trailing content after the object");
                for (char const* required : {
                    "nonce", "barrierId", "epoch", "graphRevision",
                    "planDigest", "contextDigest", "missing", "rejected" })
                {
                    if (seen.count(required) == 0)
                        return Fail(error, std::string("missing '") + required + "'");
                }
                return true;
            }

        private:
            std::string_view text_;
            std::size_t pos_{ 0 };

            char Peek() const { return pos_ < text_.size() ? text_[pos_] : '\0'; }
            void SkipWs()
            {
                while (pos_ < text_.size() &&
                       (text_[pos_] == ' ' || text_[pos_] == '\t' ||
                        text_[pos_] == '\r' || text_[pos_] == '\n'))
                    ++pos_;
            }
            bool Consume(char expected)
            {
                if (Peek() != expected) return false;
                ++pos_;
                return true;
            }
            static bool Fail(std::string& error, std::string const& message)
            {
                error = "The sentinel payload is invalid: " + message + ".";
                return false;
            }
            static void AppendUtf8(std::string& out, unsigned int cp)
            {
                if (cp < 0x80)
                {
                    out.push_back(static_cast<char>(cp));
                }
                else if (cp < 0x800)
                {
                    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                }
                else if (cp < 0x10000)
                {
                    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                }
                else
                {
                    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                }
            }
            bool ReadHex4(unsigned int& value)
            {
                if (pos_ + 4 > text_.size()) return false;
                value = 0;
                for (int i = 0; i < 4; ++i)
                {
                    char const h = text_[pos_++];
                    value <<= 4;
                    if (h >= '0' && h <= '9') value |= static_cast<unsigned int>(h - '0');
                    else if (h >= 'a' && h <= 'f') value |= static_cast<unsigned int>(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') value |= static_cast<unsigned int>(h - 'A' + 10);
                    else return false;
                }
                return true;
            }
            bool ReadString(std::string& out)
            {
                if (!Consume('"')) return false;
                out.clear();
                while (pos_ < text_.size())
                {
                    char const c = text_[pos_++];
                    if (c == '"') return true;
                    if (static_cast<unsigned char>(c) < 0x20) return false;
                    if (c != '\\')
                    {
                        out.push_back(c);
                        continue;
                    }
                    if (pos_ >= text_.size()) return false;
                    char const esc = text_[pos_++];
                    switch (esc)
                    {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u':
                    {
                        unsigned int cp = 0;
                        if (!ReadHex4(cp)) return false;
                        if (cp >= 0xD800 && cp <= 0xDBFF)
                        {
                            if (pos_ + 2 > text_.size() || text_[pos_] != '\\' || text_[pos_ + 1] != 'u')
                                return false;
                            pos_ += 2;
                            unsigned int low = 0;
                            if (!ReadHex4(low) || low < 0xDC00 || low > 0xDFFF) return false;
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                        }
                        else if (cp >= 0xDC00 && cp <= 0xDFFF)
                        {
                            return false;
                        }
                        AppendUtf8(out, cp);
                        break;
                    }
                    default: return false;
                    }
                }
                return false;
            }
            // Canonical unsigned integer text only: no sign, no leading zero.
            bool ReadUnsigned(std::string& out)
            {
                std::size_t const start = pos_;
                while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') ++pos_;
                if (pos_ == start) return false;
                std::string_view const digits = text_.substr(start, pos_ - start);
                if (digits.size() > 1 && digits.front() == '0') return false;
                if (digits.size() > 20) return false;
                out.assign(digits);
                return true;
            }
            bool ReadStringArray(std::vector<std::string>& out)
            {
                out.clear();
                if (!Consume('[')) return false;
                SkipWs();
                if (Consume(']')) return true;
                for (;;)
                {
                    SkipWs();
                    std::string item;
                    if (!ReadString(item)) return false;
                    out.push_back(std::move(item));
                    SkipWs();
                    if (Consume(',')) continue;
                    if (Consume(']')) return true;
                    return false;
                }
            }
        };
    }

    PlanApplicationSentinel ParsePlanApplicationSentinel(std::string const& responseText)
    {
        PlanApplicationSentinel out;

        // Collect every sentinel-prefixed line first. Exactly one is required:
        // zero carries no machine-readable evidence and more than one is
        // ambiguous, and neither may be resolved by picking one.
        std::vector<std::string> payloads;
        std::istringstream lines(responseText);
        std::string line;
        while (std::getline(lines, line))
        {
            std::string const trimmed = TrimUtf8(line);
            if (!IsSentinelLine(trimmed)) continue;
            std::size_t pos = kPlanApplicationSentinel.size();
            while (pos < trimmed.size() && (trimmed[pos] == ' ' || trimmed[pos] == '\t')) ++pos;
            payloads.push_back(trimmed.substr(pos));
        }

        if (payloads.empty())
        {
            out.parseErrorEn = "No MAYASABA_PLAN_APPLICATION sentinel line was present.";
            return out;
        }
        if (payloads.size() > 1)
        {
            out.sentinelAmbiguous = true;
            out.parseErrorEn = "More than one MAYASABA_PLAN_APPLICATION sentinel line was present.";
            return out;
        }

        // Strict, self-contained grammar validation. A rejected payload leaves
        // no partially read fields behind for a caller to mistake as evidence.
        SentinelPayloadParser parser(payloads.front());
        std::string error;
        if (!parser.Parse(out, error))
        {
            out = PlanApplicationSentinel{};
            out.parseErrorEn = error;
            return out;
        }

        out.sentinelPresent = true;
        return out;
    }

    InvocationOutcome InvokeHeadlessTurn(InvocationRequest const& request)
    {
        InvocationOutcome outcome;

        if (!IsSupportedProfile(request.operationProfile))
        {
            outcome.ok = false;
            outcome.errorMessage = "Operation profile '" + std::string(OperationProfileText(request.operationProfile)) +
                "' is unsupported and refused (fail-closed).";
            return outcome;
        }
        if (request.operationProfile == OperationProfile::WorkspaceWrite && !request.workspaceWriteAuthorized)
        {
            outcome.ok = false;
            outcome.errorMessage = "WorkspaceWrite profile refused: explicit task/lease write authorization is required.";
            return outcome;
        }
        if (request.projectId.empty())
        {
            // The confinement observation is bound to a project; an unbound
            // proof could be reused anywhere, so refuse before launching.
            outcome.ok = false;
            outcome.errorMessage =
                "The invocation has no project identity, so no confinement observation can be bound to it; refusing before launch.";
            return outcome;
        }

        auto const admission = VerifySessionAdmissionAndConfinement(
            request.cli, request.executablePath, request.expectedSha256,
            request.projectRoot, request.executionDirectory, request.operationProfile,
            request.confinementMode, request.allowNetwork);
        if (!admission.admitted)
        {
            outcome.ok = false;
            outcome.errorMessage = admission.reasonEn;
            return outcome;
        }

        auto const rootCheck = kernel::ValidateExecutionDirectory(request.projectRoot);
        auto const execCheck = (request.operationProfile == OperationProfile::WorkspaceWrite)
            ? kernel::ValidateExecutionDirectory(request.executionDirectory)
            : kernel::ValidateExecutionDirectory(request.executionDirectory, request.projectRoot);
        if (!rootCheck.safe || !execCheck.safe)
        {
            outcome.ok = false;
            outcome.errorMessage = "Canonical root or execution directory validation failed.";
            return outcome;
        }

        std::wstring args;
        std::string stdinPayload;
        std::string argErr;
        if (!BuildSafeArguments(request.cli, execCheck.canonicalPath, request.sessionRef, request.prompt,
                                args, stdinPayload, argErr, request.operationProfile))
        {
            outcome.ok = false;
            outcome.errorMessage = argErr;
            return outcome;
        }

        kernel::Spec launch;
        std::wstring ext;
        auto const dot = request.executablePath.find_last_of(L'.');
        if (dot != std::wstring::npos) ext = FoldCase(request.executablePath.substr(dot));

        if (ext == L".cmd" || ext == L".bat")
        {
            wchar_t sysDir[MAX_PATH]{};
            UINT const len = GetSystemDirectoryW(sysDir, static_cast<UINT>(std::size(sysDir)));
            if (len == 0 || len >= std::size(sysDir))
            {
                outcome.errorMessage = "Could not locate system command processor for CLI shim.";
                return outcome;
            }
            launch.applicationPath = std::wstring(sysDir, len) + L"\\cmd.exe";
            launch.arguments = L"/d /s /c \"\"" + request.executablePath + L"\" " + args + L"\"";
        }
        else
        {
            launch.applicationPath = request.executablePath;
            launch.arguments = args;
        }
        launch.workingDirectory = execCheck.canonicalPath;
        launch.requireSafeWorkingDirectory = true;
        launch.protectedCanonicalRoot = rootCheck.canonicalPath;
        launch.confinementMode = request.confinementMode;
        launch.requireConfinement = true;
        launch.allowNetwork = request.allowNetwork;
        launch.allowedReadRoots = request.allowedReadRoots;
        launch.forbiddenPaths = request.forbiddenPaths;
        if (request.operationProfile == OperationProfile::WorkspaceWrite)
        {
            launch.confinedRootDirectory = execCheck.canonicalPath;
            launch.allowedWriteRoots.push_back(execCheck.canonicalPath);
        }
        else
        {
            launch.confinedRootDirectory = rootCheck.canonicalPath;
            launch.allowedWriteRoots.clear();
        }
        launch.standardInput = std::move(stdinPayload);

        kernel::Limits limits;
        limits.wallClock = request.wallClock;
        limits.maxCaptureBytes = request.maxCaptureBytes;

        auto proc = std::make_shared<kernel::Process>(kernel::Launch(launch, limits));
        if (request.onProcessLaunched) request.onProcessLaunched(proc);

        auto const kOutcome = proc->wait();
        outcome.exitCode = kOutcome.exitCode;
        outcome.processId = kOutcome.processId;
        outcome.peakTreeProcesses = kOutcome.peakTreeProcesses;
        outcome.elapsed = kOutcome.elapsed;
        outcome.cancelled = kOutcome.cancelled;
        outcome.timedOut = kOutcome.timedOut;
        outcome.confinementApplied = kOutcome.confinementApplied;
        outcome.effectiveIntegrityRid = kOutcome.effectiveIntegrityRid;
        outcome.isRestrictedToken = kOutcome.isRestrictedToken;
        outcome.isAppContainer = kOutcome.isAppContainer;

        if (kOutcome.cancelled)
        {
            outcome.ok = false;
            outcome.errorMessage = "Operation cancelled immediately by explicit Stop.";
            return outcome;
        }
        if (kOutcome.timedOut)
        {
            outcome.ok = false;
            outcome.errorMessage = "CLI invocation exceeded its wall-clock bound (" +
                std::to_string(request.wallClock.count()) + " ms) and its process tree was terminated.";
            return outcome;
        }
        if (kOutcome.error != kernel::Error::None)
        {
            outcome.ok = false;
            outcome.errorMessage = "Process launch failed: " + std::string(kernel::ErrorText(kOutcome.error)) +
                (kOutcome.diagnostic.empty() ? "" : (" " + WideToUtf8(kOutcome.diagnostic)));
            return outcome;
        }

        // ---- recorded confinement observation -----------------------------
        // The kernel read the child's token before resuming it, so a successful
        // launch tells us what was actually applied. The proof is built from
        // that observation only, never from the requested mode alone, and it is
        // not proof that the boundary is effective (C10 gate I3 stays open).
        policy::ConfinementProof proof;
        proof.projectId = request.projectId;
        switch (request.confinementMode)
        {
        case kernel::ConfinementMode::AppContainer:
            proof.mode = policy::ConfinementMode::AppContainer;
            break;
        case kernel::ConfinementMode::RestrictedLowIntegrity:
            proof.mode = policy::ConfinementMode::RestrictedLowIntegrity;
            break;
        case kernel::ConfinementMode::None:
        default:
            break;
        }
        proof.observation = policy::ConfinementObservation::KernelTokenTelemetry;
        proof.effectiveIntegrityRid = kOutcome.effectiveIntegrityRid;
        proof.isRestrictedToken = kOutcome.isRestrictedToken;
        proof.isAppContainer = kOutcome.isAppContainer;
        proof.evidenceId = "kernel-launch:" + request.projectId + ":" +
            (request.expectedSha256.empty() ? std::string("unpinned") : request.expectedSha256.substr(0, 16)) + ":" +
            std::to_string(kOutcome.processId) + ":" + kernel::ConfinementModeText(request.confinementMode);

        if (proof.mode == policy::ConfinementMode::Unproven ||
            kOutcome.confinementApplied != request.confinementMode)
        {
            outcome.ok = false;
            outcome.errorMessage =
                "The launched process did not report the confinement that was requested; "
                "refusing to report this invocation as confined.";
            return outcome;
        }

        policy::OperationProfile proofProfile;
        proofProfile.profileId = "adapter.observed-confinement";
        proofProfile.confinementMode = proof.mode;
        proofProfile.confinementProof = proof;
        proofProfile.networkPolicy = request.allowNetwork
            ? policy::NetworkPolicy::ApprovedWebToolsOnly
            : policy::NetworkPolicy::Denied;
        proofProfile.requireOsNetworkIsolation = !request.allowNetwork;
        proofProfile.allowedActions = {
            policy::MaterialAction::ReadWorkspace,
            policy::MaterialAction::ExecuteCommand
        };
        if (request.operationProfile == OperationProfile::WorkspaceWrite)
        {
            proofProfile.allowedActions.push_back(policy::MaterialAction::WriteWorkspace);
        }
        auto const proofDecision = policy::PolicyEngine::ValidateConfinementPolicy(
            proofProfile,
            policy::ActorKind::Agent,
            request.operationProfile == OperationProfile::WorkspaceWrite
                ? policy::MaterialAction::WriteWorkspace
                : policy::MaterialAction::ExecuteCommand,
            request.projectId);
        if (!proofDecision.allowed)
        {
            outcome.ok = false;
            outcome.errorMessage = "Confinement observation refused: " + proofDecision.messageEn;
            return outcome;
        }
        InvocationOutcome parsed = ParseCliOutput(request.cli, kOutcome.standardOutput, kOutcome.standardError, kOutcome.exitCode);
        // The verified observation travels with the returned record, not the
        // local one, so a caller can never receive an invocation whose proof
        // was dropped on the way out.
        parsed.confinementProof = proof;
        parsed.processId = kOutcome.processId;
        parsed.peakTreeProcesses = kOutcome.peakTreeProcesses;
        parsed.elapsed = kOutcome.elapsed;
        parsed.cancelled = kOutcome.cancelled;
        parsed.timedOut = kOutcome.timedOut;
        parsed.confinementApplied = kOutcome.confinementApplied;
        parsed.effectiveIntegrityRid = kOutcome.effectiveIntegrityRid;
        parsed.isRestrictedToken = kOutcome.isRestrictedToken;
        parsed.isAppContainer = kOutcome.isAppContainer;
        return parsed;
    }
}
