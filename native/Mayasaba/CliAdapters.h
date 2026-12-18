#pragma once
// Layer 4: Native CLI Protocol Adapters (pch-free, WinUI-independent).
//
// Translates controller-issued project-scoped operations into headless,
// non-bypass CLI invocations routed exclusively through Local Execution Kernel
// (ExecutionKernel.h). Model, provider, and credential configuration remain
// strictly user-owned in each external CLI.

#include "AgentGateway.h"
#include "ExecutionKernel.h"
#include "PolicyEngine.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cwctype>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mayasaba::adapters
{
    enum class OperationProfile
    {
        ChatReadOnly = 0,
        RepoDiscoveryReadOnly,
        WorkspaceWrite,
        Unsupported
    };

    char const* OperationProfileText(OperationProfile) noexcept;

    // Explicit, default-off development escape hatch. True only when the
    // process environment holds MAYASABA_DEV_UNCONFINED=1 (exactly "1"; any
    // other value, an absent variable or an over-long value is false).
    //
    // When true, InvokeHeadlessTurn launches the CLI with the caller's own
    // token instead of an OS confinement boundary. That is a deliberate
    // weakening of the product's containment guarantee, authorized for local
    // development only: the invocation records `devUnconfined` and no
    // confinement proof, and its result must never be cited as confined
    // execution evidence. The default posture is unchanged.
    bool DevUnconfinedExecutionRequested() noexcept;

    // ----------------------------------------------------------------------
    // Pure argument and protocol helpers
    // ----------------------------------------------------------------------
    //
    // Each helper below is the whole of its decision, defined inline so the
    // headless oracles exercise exactly the code the adapter runs instead of a
    // copy of it.

    // The session-reference grammar. A CLI session id is resumed only when it
    // is 1-128 characters of A-Z, a-z, 0-9, '-' or '_'; anything else is
    // refused rather than embedded in an argument string.
    inline bool IsSafeSessionToken(std::string const& value)
    {
        if (value.empty() || value.size() > 128) return false;
        return std::all_of(value.begin(), value.end(), [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                   (c >= '0' && c <= '9') || c == '-' || c == '_';
        });
    }

    // The English refusal for a non-empty session reference that cannot be
    // resumed, or an empty string when the reference is absent or safe. A
    // caller must refuse on a non-empty result: silently dropping the
    // reference would start a fresh session while the caller asked to resume.
    // The reference is quoted as bounded, printable text so a hostile value
    // cannot inject control characters into the diagnostic.
    inline std::string SessionReferenceError(std::string const& sessionRef)
    {
        if (sessionRef.empty() || IsSafeSessionToken(sessionRef)) return {};
        std::size_t const shownChars = std::min<std::size_t>(sessionRef.size(), 64);
        std::string shown = sessionRef.substr(0, shownChars);
        for (char& c : shown)
        {
            unsigned char const byte = static_cast<unsigned char>(c);
            if (byte < 0x20 || byte == 0x7F) c = '?';
        }
        if (sessionRef.size() > shownChars) shown += "...";
        return "The session reference \"" + shown + "\" is not a valid session token "
            "(allowed: 1-128 characters of A-Z, a-z, 0-9, '-' and '_'); refusing to start a fresh session in its place.";
    }

    // True when `args` carries an approval-bypass switch, a model/provider
    // override, or a --permission-mode other than the two this adapter builds
    // (`plan`, `acceptEdits`). Matching only a denylist would miss a mode the
    // CLI accepts under another spelling - Claude Code's bypass is
    // `--permission-mode bypassPermissions`, two tokens rather than a single
    // `--flag` - so permission modes are checked against the exact allowed
    // values instead.
    inline bool ContainsForbiddenCliSwitch(std::wstring const& args)
    {
        std::wstring lower = args;
        for (wchar_t& c : lower) c = static_cast<wchar_t>(towlower(c));
        for (wchar_t const* forbidden : {
            L"--yolo", L"--auto", L"--dangerously-skip-permissions",
            L"--allow-dangerously-skip-permissions", L"--provider", L"--model",
            L" -m ", L"--api-key", L"--base-url" })
        {
            if (lower.find(forbidden) != std::wstring::npos) return true;
        }

        std::wstring const flag = L"--permission-mode";
        std::size_t pos = 0;
        while ((pos = args.find(flag, pos)) != std::wstring::npos)
        {
            pos += flag.size();
            if (pos < args.size() && args[pos] == L'=') ++pos;
            while (pos < args.size() && (args[pos] == L' ' || args[pos] == L'\t')) ++pos;
            std::size_t end = pos;
            while (end < args.size() && args[end] != L' ' && args[end] != L'\t' && args[end] != L'"') ++end;
            std::wstring const value = args.substr(pos, end - pos);
            if (value != L"plan" && value != L"acceptEdits") return true;
            pos = end;
        }
        return false;
    }

    // Appends one Unicode code point to `out` as UTF-8.
    inline void AppendUtf8CodePoint(std::string& out, unsigned int codePoint)
    {
        if (codePoint < 0x80)
        {
            out.push_back(static_cast<char>(codePoint));
        }
        else if (codePoint < 0x800)
        {
            out.push_back(static_cast<char>(0xC0 | (codePoint >> 6)));
            out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
        }
        else if (codePoint < 0x10000)
        {
            out.push_back(static_cast<char>(0xE0 | (codePoint >> 12)));
            out.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
        }
        else
        {
            out.push_back(static_cast<char>(0xF0 | (codePoint >> 18)));
            out.push_back(static_cast<char>(0x80 | ((codePoint >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
        }
    }

    // Decodes one JSON string escape sequence, shared by every parser in this
    // layer. `pos` addresses the escape character after the backslash; on
    // success the decoded bytes are appended to `out` and `pos` moves past the
    // escape. A \u escape is decoded to UTF-8 with UTF-16 surrogate pairs
    // combined; an unpaired surrogate or malformed hex is refused without
    // appending anything, because a lone surrogate has no valid UTF-8 encoding
    // and emitting it as WTF-8 would hand a caller bytes that are not a string.
    inline bool DecodeJsonStringEscape(std::string_view text, std::size_t& pos, std::string& out)
    {
        if (pos >= text.size()) return false;
        char const esc = text[pos++];
        switch (esc)
        {
        case '"': out.push_back('"'); return true;
        case '\\': out.push_back('\\'); return true;
        case '/': out.push_back('/'); return true;
        case 'b': out.push_back('\b'); return true;
        case 'f': out.push_back('\f'); return true;
        case 'n': out.push_back('\n'); return true;
        case 'r': out.push_back('\r'); return true;
        case 't': out.push_back('\t'); return true;
        case 'u': break;
        default: return false;
        }

        auto readHex4 = [&text, &pos](unsigned int& value)
        {
            if (pos + 4 > text.size()) return false;
            value = 0;
            for (int i = 0; i < 4; ++i)
            {
                char const h = text[pos++];
                value <<= 4;
                if (h >= '0' && h <= '9') value |= static_cast<unsigned int>(h - '0');
                else if (h >= 'a' && h <= 'f') value |= static_cast<unsigned int>(h - 'a' + 10);
                else if (h >= 'A' && h <= 'F') value |= static_cast<unsigned int>(h - 'A' + 10);
                else return false;
            }
            return true;
        };

        unsigned int codePoint = 0;
        if (!readHex4(codePoint)) return false;
        if (codePoint >= 0xD800 && codePoint <= 0xDBFF)
        {
            if (pos + 2 > text.size() || text[pos] != '\\' || text[pos + 1] != 'u') return false;
            pos += 2;
            unsigned int low = 0;
            if (!readHex4(low) || low < 0xDC00 || low > 0xDFFF) return false;
            codePoint = 0x10000 + ((codePoint - 0xD800) << 10) + (low - 0xDC00);
        }
        else if (codePoint >= 0xDC00 && codePoint <= 0xDFFF)
        {
            return false;
        }
        AppendUtf8CodePoint(out, codePoint);
        return true;
    }

    struct InvocationRequest
    {
        gateway::Cli cli{ gateway::Cli::Hermes };
        OperationProfile operationProfile{ OperationProfile::ChatReadOnly };
        bool workspaceWriteAuthorized{ false };
        // OS-level confinement boundary. `None` is refused for agent profiles
        // unless the explicit MAYASABA_DEV_UNCONFINED development override is
        // active (see DevUnconfinedExecutionRequested above).
        kernel::ConfinementMode confinementMode{ kernel::ConfinementMode::RestrictedLowIntegrity };
        // When false, OS-level network denial is required (AppContainer only).
        bool allowNetwork{ true };
        std::vector<std::wstring> allowedReadRoots;
        std::vector<std::wstring> forbiddenPaths;
        std::wstring executablePath;
        // Required: the SHA-256 recorded with the pin. An empty digest is
        // refused by admission rather than treated as "nothing to check".
        std::string expectedSha256;
        std::wstring projectRoot;
        std::wstring executionDirectory;
        std::string projectId;
        std::string sessionRef;       // Optional prior CLI session ID to resume
        std::string prompt;           // UTF-8 prompt payload
        std::chrono::milliseconds wallClock{ 90000 };
        std::size_t maxCaptureBytes{ 256u << 10 };
        // Registered immediately after Kernel launch so explicit Stop cancels the tree.
        std::function<void(std::shared_ptr<kernel::Process> const&)> onProcessLaunched;
    };

    // Bounds on native web-tool event capture. A CLI's output is already bounded
    // by maxCaptureBytes; these bound what is retained from it, so one long
    // research turn cannot turn into unbounded memory or a huge inherited record.
    constexpr std::size_t kMaxNativeWebToolEvents = 16;
    constexpr std::size_t kMaxNativeWebToolUrlBytes = 2048;
    constexpr std::size_t kMaxNativeWebToolQueryBytes = 1024;
    constexpr std::size_t kMaxNativeWebToolResultIdBytes = 200;

    // One native web-tool event the adapter observed in a CLI's own
    // machine-readable output record.
    //
    // This is a controller observation of the CLI's protocol record, never the
    // model's prose about what it did: a sentence claiming a fetch produces no
    // event. A SEARCH event is a result snippet and carries no content digest,
    // because a snippet is not the page. A FETCH event names the URL a native
    // extract/fetch tool actually retrieved and the SHA-256 of the content bytes
    // observed in that tool result; `contentBytes` says how many bytes were
    // hashed so a digest of truncated content is not mistaken for a digest of a
    // whole page. `nativeToolResultId` is the CLI's own result identity, so an
    // event stays traceable to the record it came from.
    enum class NativeWebToolEventKind
    {
        SearchSnippet = 0,
        FetchedPage
    };

    struct NativeWebToolEvent
    {
        NativeWebToolEventKind kind{ NativeWebToolEventKind::SearchSnippet };
        std::string url;
        std::string query;             // search query, when the tool reported one
        std::string contentSha256;      // lowercase hex of observed fetched bytes; empty for a snippet
        std::size_t contentBytes{ 0 };  // bytes hashed for contentSha256
        std::string nativeToolResultId;
        std::string observedAtUtc;     // the CLI record's own timestamp, ISO-8601 UTC, or empty
    };

    // What one CLI's invoked output protocol can expose about native web tools.
    //
    // A statement about the protocol, not a probe of the CLI's configured
    // backend: a protocol that can expose the event may still produce none in a
    // turn where no web tool ran. `reasonEn` always says which case applies.
    struct NativeWebToolObservation
    {
        bool searchEventsExposed{ false };
        bool fetchEventsExposed{ false };
        // Web-tool records that produced no event: the retention bound was
        // reached, the payload was unreadable (e.g. truncated by the CLI's own
        // output cap) or a digest could not be computed. Reported rather than
        // silently dropped.
        std::size_t eventsDroppedAtBound{ 0 };
        std::size_t resultsUnreadable{ 0 };
        std::string reasonEn;
    };

    struct InvocationOutcome
    {
        bool ok{ false };
        bool cancelled{ false };
        bool timedOut{ false };
        std::string responseText;
        // Native web-tool events observed in this invocation's own output
        // stream, bounded by kMaxNativeWebToolEvents, and what the invoked
        // protocol can expose. An empty list verifies nothing.
        std::vector<NativeWebToolEvent> webToolEvents;
        NativeWebToolObservation nativeWebTools;
        std::string observedSessionRef;
        std::string errorMessage;     // English diagnostic, free of credentials
        std::uint32_t exitCode{ 0 };
        std::uint32_t processId{ 0 };
        std::size_t peakTreeProcesses{ 0 };
        std::chrono::milliseconds elapsed{ 0 };
        kernel::ConfinementMode confinementApplied{ kernel::ConfinementMode::None };
        std::uint32_t effectiveIntegrityRid{ 0 };
        bool isRestrictedToken{ false };
        bool isAppContainer{ false };
        // Recorded observation of the confinement the kernel actually applied.
        // Present only after the kernel verified the launched child's token
        // before resuming it; absent means the invocation has no proof and must
        // not be reported as confined. It is not proof of effectiveness (I3).
        std::optional<policy::ConfinementProof> confinementProof;
        // True only when MAYASABA_DEV_UNCONFINED=1 caused this invocation to run
        // without an OS confinement boundary. It is a development marker, not a
        // capability: `confinementProof` is empty and the observed token is the
        // caller's own.
        bool devUnconfined{ false };
    };

    struct SessionAdmissionCheck
    {
        bool admitted{ false };
        std::string observedCapabilities;
        std::string reasonEn;
        // Never populated by admission: admission runs before any process exists,
        // so it can validate the requested mechanism but cannot observe it. It is
        // present so "admission does not claim proof" is checkable rather than prose.
        std::optional<policy::ConfinementProof> confinementProof;
    };

    // Validates project root, execution directory containment (rejecting
    // FILE_ATTRIBUTE_REPARSE_POINT inside the execution target), pinned SHA-256
    // identity, the requested confinement mechanism's admissibility, operation
    // profile validity, and strict absence of forbidden bypass/model/provider
    // flags. It cannot prove confinement: no process exists yet, so the applied
    // mode is observed by the kernel at launch and returned as
    // InvocationOutcome::confinementProof. It is never proof of effectiveness (I3).
    SessionAdmissionCheck VerifySessionAdmissionAndConfinement(
        gateway::Cli cli,
        std::wstring const& executablePath,
        std::string const& expectedSha256,
        std::wstring const& projectRoot,
        std::wstring const& executionDirectory,
        OperationProfile profile = OperationProfile::ChatReadOnly,
        kernel::ConfinementMode confinementMode = kernel::ConfinementMode::RestrictedLowIntegrity,
        bool allowNetwork = true,
        bool devUnconfined = false);

    // Builds the controller-issued CLI argument string (without shell interpolation
    // or model/provider overrides) and verifies it contains no forbidden switches.
    bool BuildSafeArguments(
        gateway::Cli cli,
        std::wstring const& executionDirectory,
        std::string const& sessionRef,
        std::string const& prompt,
        std::wstring& argsOut,
        std::string& stdinOut,
        std::string& errorOut,
        OperationProfile profile = OperationProfile::ChatReadOnly);

    // What this CLI's invoked output protocol can expose about native web
    // tools, and the precise reason when it exposes none. It is the single
    // source of that statement: ParseCliOutput attaches the same observation to
    // every outcome, and the research engine reads it rather than restating the
    // protocol in a second place.
    NativeWebToolObservation ObserveNativeWebToolProtocol(gateway::Cli cli);

    // Parses one CLI's native JSON / JSONL stdout + stderr into structured text,
    // session ID, exact failure diagnostics, and any bounded native web-tool
    // events the protocol exposes. Pure helper for unit testing.
    InvocationOutcome ParseCliOutput(
        gateway::Cli cli,
        std::string const& stdoutBytes,
        std::string const& stderrBytes,
        std::uint32_t exitCode);

    // The one machine-readable plan-application line a CLI may emit:
    //   MAYASABA_PLAN_APPLICATION {"nonce":"...","barrierId":"...","epoch":0,
    //     "graphRevision":0,"planDigest":"...","contextDigest":"...",
    //     "missing":[],"rejected":[]}
    //
    // Parsing is strict and never guesses. `sentinelPresent` is true only when
    // exactly one sentinel line is present, its payload is a JSON object with
    // exactly the eight registered keys, each has the registered type, no key is
    // repeated and nothing follows the object. Zero lines, several lines,
    // malformed or non-JSON payloads leave `sentinelPresent` false; several lines
    // also set `sentinelAmbiguous`. A caller must treat every such result as
    // ACK-only.
    struct PlanApplicationSentinel
    {
        bool sentinelPresent{ false };
        bool sentinelAmbiguous{ false };
        std::string nonce;
        std::string barrierId;
        std::string epoch;         // canonical decimal text of the echoed number
        std::string graphRevision; // canonical decimal text of the echoed number
        std::string planDigest;
        std::string contextDigest;
        std::vector<std::string> missing;
        std::vector<std::string> rejected;
        std::string parseErrorEn;
    };

    PlanApplicationSentinel ParsePlanApplicationSentinel(std::string const& responseText);

    // Launches the CLI through Local Execution Kernel under bounded limits and
    // parses its native JSON output. Never fabricates a reply on failure.
    InvocationOutcome InvokeHeadlessTurn(InvocationRequest const& request);
}
