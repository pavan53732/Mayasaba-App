// Tests for the first slice of the UXE-08 Research Engine.
//
// These tests exercise the controller service, the pinned output grammar and
// the durable records it writes, against a REAL temporary Storage and a FAKE
// dispatcher. No CLI was launched, no network request was made, and no finding
// here was produced by a live agent. The dispatcher is where a CLI's own native
// web tools would run; in this test it returns fixed strings.
//
// Native web-tool events are exercised from RECORDED PROTOCOL FIXTURES: JSON
// records shaped exactly as the installed Hermes stream-json emitter writes
// them (hermes_cli/stream_json.py), fed to the adapter's pure parser. No CLI was
// launched and no network request was made, so a fixture proves what the parser
// does with that record, never that a live agent produced one.

#include "../Mayasaba/CanonicalJson.h"
#include "../Mayasaba/CliAdapters.h"
#include "../Mayasaba/McfDispatcher.h"
#include "../Mayasaba/ResearchEngine.h"
#include "../Mayasaba/ResearchCliDispatcher.h"
#include "../Mayasaba/ResearchViewerProjection.h"
#include "../Mayasaba/Sha256Hex.h"
#include "../Mayasaba/Storage.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace
{
    int g_checks = 0;
    int g_failures = 0;
    int g_cases = 0;

    void Expect(bool condition, std::string const& what)
    {
        ++g_checks;
        if (!condition)
        {
            ++g_failures;
            std::cout << "FAIL: " << what << "\n";
        }
    }

    void Run(char const* name, void (*body)())
    {
        ++g_cases;
        int const before = g_failures;
        try
        {
            body();
        }
        catch (std::exception const& ex)
        {
            ++g_failures;
            std::cout << "FAIL: " << name << " threw: " << ex.what() << "\n";
        }
        catch (...)
        {
            ++g_failures;
            std::cout << "FAIL: " << name << " threw an unknown exception\n";
        }
        if (g_failures == before) std::cout << "PASS: " << name << "\n";
    }

    using mayasaba::ResearchFindingStorageRecord;
    using mayasaba::ResearchSessionStorageRecord;
    using mayasaba::Storage;
    using namespace mayasaba::research;

    // A canonical project UUID: the durable MCF prompt record is identified by
    // the project's canonical domain id, so a readable legacy key cannot stand
    // in for it.
    constexpr char const* kProject = "11111111-1111-4111-8111-111111111111";
    constexpr char const* kQuestion = "Which retention policy applies to completed operation logs?";

    // ------------------------------------------------------------------
    // Fixtures. Every claim and title below is ordinary English so that the
    // product's English-only gate is exercised on its own merits.
    // ------------------------------------------------------------------
    ResearchRequest Request(std::string const& sessionId, bool authorized = true)
    {
        ResearchRequest request;
        request.sessionId = sessionId;
        request.projectId = kProject;
        request.questionId = "question-1";
        request.questionEn = kQuestion;
        request.authorizedScopeDigest = "scope-digest-1";
        request.contextDigest = "context-digest-1";
        request.approvedEpoch = 7;
        request.researchAuthorized = authorized;
        return request;
    }

    std::string SourceLine(std::string const& origin, std::string const& title,
                           std::string const& path, std::string const& accessed)
    {
        return origin + " | " + title + " | " + path + " | - | " + accessed;
    }

    std::string Block(std::string const& claim, std::vector<std::string> const& sources)
    {
        std::string out = "MAYASABA_RESEARCH_V1\n";
        out += "CLAIM: " + claim + "\n";
        for (auto const& source : sources) out += "SOURCE: " + source + "\n";
        out += "END_MAYASABA_RESEARCH_V1\n";
        return out;
    }

    std::string Unavailable(std::string const& reason)
    {
        return "MAYASABA_RESEARCH_UNAVAILABLE: " + reason + "\n";
    }

    // A JSON string literal, for embedding one JSON document inside another
    // record's string field exactly as a CLI emits a tool result.
    std::string JsonString(std::string const& value)
    {
        std::string out = "\"";
        for (char const c : value)
        {
            switch (c)
            {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out.push_back(c); break;
            }
        }
        out += "\"";
        return out;
    }

    struct FakeDispatcher
    {
        std::map<std::string, std::string> outputs;
        // Native web-tool events this fake reports for a CLI, standing in for
        // what the adapter observed in that CLI's own output.
        std::map<std::string, std::vector<ResearchToolEvent>> toolEvents;
        std::vector<std::pair<std::string, std::string>> calls; // (cliKey, prompt)

        // Optional durability probe. When requireDurableReceipt is set, each
        // call checks that the prompt's MCF operation receipt is already
        // COMMITTED, which can only be true if the engine persisted the prompt
        // before invoking this transport.
        Storage* store{ nullptr };
        std::string projectId;
        std::string sessionId;
        bool requireDurableReceipt{ false };
        bool receiptObservedBeforeEveryCall{ true };
        std::vector<std::string> operationIds;

        ResearchDispatcher Fn()
        {
            return [this](std::string const& cliKey, std::string const& prompt)
            {
                calls.emplace_back(cliKey, prompt);
                if (requireDurableReceipt)
                {
                    std::string const operationKey = ResearchPromptOperationKey(sessionId, cliKey);
                    std::string const operationId =
                        mayasaba::mcf::StableOperationUuid(projectId, operationKey);
                    operationIds.push_back(operationId);
                    std::optional<mayasaba::delivery::CommandReceipt> receipt;
                    if (store) receipt = store->ReceiptForOperation(operationId);
                    if (!receipt ||
                        receipt->resultKind != mayasaba::delivery::ResultKind::Committed)
                        receiptObservedBeforeEveryCall = false;
                }
                ResearchDispatch dispatch;
                auto const it = outputs.find(cliKey);
                if (it == outputs.end())
                {
                    dispatch.ok = false;
                    dispatch.errorEn = "The fake has no output for this CLI.";
                    return dispatch;
                }
                dispatch.ok = true;
                dispatch.output = it->second;
                auto const events = toolEvents.find(cliKey);
                if (events != toolEvents.end())
                {
                    dispatch.observedToolEvents = events->second;
                    dispatch.nativeWebToolReasonEn = "fixture: the fake reports recorded events.";
                }
                return dispatch;
            };
        }
    };

    std::size_t CallCount(FakeDispatcher const& fake, std::string const& cliKey)
    {
        std::size_t count = 0;
        for (auto const& call : fake.calls)
            if (call.first == cliKey) ++count;
        return count;
    }

    std::string SourceLineWithHash(std::string const& origin, std::string const& title,
                                   std::string const& path, std::string const& sha,
                                   std::string const& accessed)
    {
        return origin + " | " + title + " | " + path + " | " + sha + " | " + accessed;
    }

    ResearchToolEvent FetchEvent(std::string const& url, std::string const& sha)
    {
        ResearchToolEvent event;
        event.kind = ResearchToolEventKind::FetchedPage;
        event.cliKey = "hermes";
        event.url = url;
        event.contentSha256 = sha;
        event.nativeToolResultId = "native-tool-result-1";
        event.observedAtUtc = "2026-12-16T00:00:00Z";
        return event;
    }

    ResearchToolEvent SnippetEvent(std::string const& url, std::string const& query)
    {
        ResearchToolEvent event;
        event.kind = ResearchToolEventKind::SearchSnippet;
        event.cliKey = "hermes";
        event.url = url;
        event.query = query;
        event.observedAtUtc = "2026-12-16T00:00:00Z";
        return event;
    }

    std::filesystem::path FreshFolder(std::string const& name)
    {
        auto const folder = std::filesystem::temp_directory_path() / ("mayasaba-" + name);
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
        std::filesystem::create_directories(folder);
        return folder;
    }

    std::string ReadAllBytes(std::filesystem::path const& path)
    {
        std::ifstream in(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    // ------------------------------------------------------------------
    // 1. Complete: three valid blocks -> COMPLETE, three findings persisted.
    // ------------------------------------------------------------------
    void CompleteRun()
    {
        auto const folder = FreshFolder("research-engine-complete");
        {
            Storage store(folder / "research.db");
            store.BindProject(kProject, "Research", "C:/Projects/Research");

            std::string const hermesSource =
                SourceLine("repository", "Project document", "docs/hermes.md",
                           "2026-12-10T08:05:00Z");
            FakeDispatcher fake;
            // The same source twice is recorded once; a second source with a
            // different sha256 is a distinct source, and its hash is kept as
            // attribution only.
            fake.outputs["hermes"] = Block("The answer is in the document.",
                                           { hermesSource, hermesSource,
                                             "repository | Project document | docs/hermes.md | " +
                                                 std::string(64, 'a') + " | -" });
            fake.outputs["kilo-code"] = Block("The value is recorded in the file.",
                                             { SourceLine("web", "Project document",
                                                          "https://example.test/kilo", "2026-12-10T09:05:00Z") });
            fake.outputs["claude-code"] = Block("The question is answered in the table.",
                                               { SourceLine("document", "Project document",
                                                            "C:/Docs/claude.pdf", "-") });

            auto const outcome = ConductResearch(store, fake.Fn(), Request("session-complete"));
            Expect(outcome.ok, "a complete run reports ok");
            Expect(outcome.state == "COMPLETE", "three findings make the session COMPLETE");
            Expect(outcome.findingsRecorded == 3, "three findings are recorded");
            Expect(outcome.unavailableClis.empty(), "no CLI is unavailable in a complete run");
            Expect(outcome.failedClis.empty(), "no CLI failed in a complete run");
            Expect(outcome.errorEn.empty(), "a conducted run reports no refusal reason");

            auto const sessions = store.LoadResearchSessions(kProject);
            Expect(sessions.size() == 1, "the session is persisted once");
            if (sessions.size() == 1)
            {
                Expect(sessions[0].state == "COMPLETE", "the persisted session state is COMPLETE");
                Expect(sessions[0].participatingClis.size() == 3,
                       "all three CLIs are recorded as participants");
                Expect(sessions[0].approvedEpoch == 7, "the approved epoch is recorded");
                Expect(sessions[0].contextDigest == "context-digest-1",
                       "the context digest is recorded");
            }

            auto const findings = store.LoadResearchFindings(kProject, "session-complete");
            Expect(findings.size() == 3, "three findings are read back for the session");
            std::set<std::string> producers;
            for (auto const& finding : findings)
            {
                producers.insert(finding.producingCli);
                Expect(finding.findingId == finding.producingCli + ":session-complete",
                       "the finding identity is cliKey + ':' + sessionId");
                Expect(finding.sessionId == "session-complete", "the finding names its session");
                Expect(finding.projectId == kProject, "the finding names its project");
                Expect(finding.verificationState == "UNVERIFIED",
                       "a finding from this slice is always UNVERIFIED");
                Expect(!finding.sources.empty(), "each finding keeps its source");
                std::string latestAccess;
                for (auto const& source : finding.sources)
                {
                    Expect(!source.verified,
                           "no citation is verified because no fetch was observed");
                    if (source.accessedAtUtc > latestAccess) latestAccess = source.accessedAtUtc;
                }
                Expect(finding.freshnessUtc == latestAccess,
                       "the finding's freshness is the latest recorded source access time");
            }
            Expect(producers.size() == 3, "each finding is attributed to a distinct CLI");

            auto const hermes = std::find_if(findings.begin(), findings.end(),
                                             [](ResearchFindingStorageRecord const& finding)
                                             { return finding.producingCli == "hermes"; });
            Expect(hermes != findings.end(), "the hermes finding is present");
            if (hermes != findings.end())
            {
                Expect(hermes->sources.size() == 2,
                       "a duplicated (pathOrUrl, sha256) source is recorded once");
                Expect(hermes->freshnessUtc == "2026-12-10T08:05:00Z",
                       "the freshness is the latest access time");
                bool hashed = false;
                for (auto const& source : hermes->sources)
                {
                    Expect(!source.verified, "a reported sha256 stays attribution only");
                    if (source.sha256 == std::string(64, 'a')) hashed = true;
                    else Expect(source.accessedAtUtc == "2026-12-10T08:05:00Z",
                                "an access time is kept verbatim");
                }
                Expect(hashed, "the reported sha256 is kept");
            }
        }
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }

    // ------------------------------------------------------------------
    // 2. Partial: one CLI unavailable -> PARTIAL with two findings.
    // ------------------------------------------------------------------
    void PartialRun()
    {
        auto const folder = FreshFolder("research-engine-partial");
        {
            Storage store(folder / "research.db");
            store.BindProject(kProject, "Research", "C:/Projects/Research");

            FakeDispatcher fake;
            fake.outputs["hermes"] = Block("The answer is in the document.",
                                           { SourceLine("repository", "Project document",
                                                        "docs/hermes.md", "2026-12-10T08:05:00Z") });
            fake.outputs["kilo-code"] = Unavailable("The question is not in the document.");
            fake.outputs["claude-code"] = Block("The value is recorded in the file.",
                                               { SourceLine("web", "Project document",
                                                            "https://example.test/claude", "2026-12-10T09:05:00Z") });

            auto const outcome = ConductResearch(store, fake.Fn(), Request("session-partial"));
            Expect(outcome.ok, "a partial run reports ok");
            Expect(outcome.state == "PARTIAL", "two findings make the session PARTIAL");
            Expect(outcome.findingsRecorded == 2, "two findings are recorded");
            Expect(outcome.unavailableClis.size() == 1 && outcome.unavailableClis[0] == "kilo-code",
                   "the unavailable CLI is named");
            Expect(outcome.failedClis.empty(), "an unavailable answer is not a failed CLI");
            Expect(store.LoadResearchFindings(kProject, "session-partial").size() == 2,
                   "exactly two findings are persisted");
            auto const sessions = store.LoadResearchSessions(kProject);
            Expect(sessions.size() == 1 && sessions[0].state == "PARTIAL",
                   "the persisted session state is PARTIAL");
        }
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }

    // ------------------------------------------------------------------
    // 3. All unavailable -> BLOCKED with no finding.
    // ------------------------------------------------------------------
    void AllUnavailable()
    {
        auto const folder = FreshFolder("research-engine-blocked");
        {
            Storage store(folder / "research.db");
            store.BindProject(kProject, "Research", "C:/Projects/Research");

            FakeDispatcher fake;
            for (char const* key : kResearchCliKeys)
                fake.outputs[key] = Unavailable("The question is not in the document.");

            auto const outcome = ConductResearch(store, fake.Fn(), Request("session-blocked"));
            Expect(!outcome.ok, "a run that recorded nothing does not report ok");
            Expect(outcome.state == "BLOCKED", "no finding makes the session BLOCKED");
            Expect(outcome.findingsRecorded == 0, "no finding is recorded");
            Expect(outcome.unavailableClis.size() == 3, "all three CLIs are named unavailable");
            Expect(store.LoadResearchFindings(kProject, "session-blocked").empty(),
                   "no finding is persisted for a blocked run");
            auto const sessions = store.LoadResearchSessions(kProject);
            Expect(sessions.size() == 1 && sessions[0].state == "BLOCKED",
                   "the blocked session is still recorded truthfully");
            Expect(fake.calls.size() == 3, "each CLI was asked exactly once");
        }
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }

    // ------------------------------------------------------------------
    // 4. Rejections: malformed output is all-or-nothing.
    // ------------------------------------------------------------------
    void Rejections()
    {
        auto const folder = FreshFolder("research-engine-rejections");
        {
            Storage store(folder / "research.db");
            store.BindProject(kProject, "Research", "C:/Projects/Research");

            std::vector<std::pair<std::string, std::string>> const bad{
                { "empty output", "" },
                { "two blocks", Block("The answer is in the document.", {}) +
                                     Block("The value is recorded in the file.", {}) },
                { "bad SOURCE field count",
                  "MAYASABA_RESEARCH_V1\nCLAIM: The answer is in the document.\n"
                  "SOURCE: repository | Project document | docs/x.md\nEND_MAYASABA_RESEARCH_V1\n" },
                { "bad sha256",
                  "MAYASABA_RESEARCH_V1\nCLAIM: The answer is in the document.\n"
                  "SOURCE: repository | Project document | docs/x.md | not-a-sha | -\n"
                  "END_MAYASABA_RESEARCH_V1\n" },
                { "nine SOURCE lines",
                  [&]
                  {
                      std::vector<std::string> sources;
                      for (int i = 0; i < 9; ++i)
                          sources.push_back(SourceLine("repository", "Project document",
                                                       "docs/x" + std::to_string(i) + ".md", "-"));
                      return Block("The answer is in the document.", sources);
                  }() },
                { "over 16 KiB",
                  "MAYASABA_RESEARCH_V1\nCLAIM: " + std::string(17000, 'a') +
                      "\nEND_MAYASABA_RESEARCH_V1\n" },
            };

            int index = 0;
            for (auto const& [name, output] : bad)
            {
                FakeDispatcher fake;
                for (char const* key : kResearchCliKeys) fake.outputs[key] = output;
                std::string const sessionId = "session-reject-" + std::to_string(index++);
                auto const outcome = ConductResearch(store, fake.Fn(), Request(sessionId));
                Expect(!outcome.ok, name + ": a rejected output does not report ok");
                Expect(outcome.state == "BLOCKED", name + ": the session is BLOCKED");
                Expect(outcome.findingsRecorded == 0, name + ": no finding is recorded");
                Expect(outcome.failedClis.size() == 3, name + ": all three CLIs failed");
                Expect(outcome.failureReasonsEn.size() == 3, name + ": every failure has a reason");
                Expect(store.LoadResearchFindings(kProject, sessionId).empty(),
                       name + ": nothing is persisted for the session");
            }
        }
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }

    // ------------------------------------------------------------------
    // 4b. A non-English claim is refused and never reaches the store.
    // ------------------------------------------------------------------
    void NonEnglishNeverStored()
    {
        auto const folder = FreshFolder("research-engine-non-english");
        std::string const nonEnglish = "La respuesta esta en el documento.";
        {
            Storage store(folder / "research.db");
            store.BindProject(kProject, "Research", "C:/Projects/Research");

            FakeDispatcher fake;
            for (char const* key : kResearchCliKeys) fake.outputs[key] = Block(nonEnglish, {});

            auto const outcome = ConductResearch(store, fake.Fn(), Request("session-non-english"));
            Expect(!outcome.ok, "a non-English claim does not report ok");
            Expect(outcome.state == "BLOCKED", "a non-English claim records no finding");
            Expect(outcome.failedClis.size() == 3, "all three CLIs failed the English gate");
            Expect(store.LoadResearchFindings(kProject, "session-non-english").empty(),
                   "no finding is persisted for non-English output");
        }
        // The text must not appear anywhere in the durable store.
        std::string const bytes = ReadAllBytes(folder / "research.db");
        Expect(!bytes.empty(), "the store file was read");
        Expect(bytes.find(nonEnglish) == std::string::npos,
               "the non-English text never appears in the store");
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }

    // ------------------------------------------------------------------
    // 4c. A non-English question is refused before anything is written.
    //
    // The dispatcher would answer with valid English blocks, so a run that was
    // not refused would persist a session and three findings; the assertions
    // that nothing is stored and no CLI was called discriminate the gate.
    // ------------------------------------------------------------------
    void NonEnglishQuestionRefused()
    {
        auto const folder = FreshFolder("research-engine-non-english-question");
        std::string const nonEnglish = "La respuesta esta en el documento.";
        {
            Storage store(folder / "research.db");
            store.BindProject(kProject, "Research", "C:/Projects/Research");

            FakeDispatcher fake;
            for (char const* key : kResearchCliKeys)
                fake.outputs[key] = Block("The answer is in the document.", {});

            ResearchRequest request = Request("session-non-english-question");
            request.questionEn = nonEnglish;
            auto const outcome = ConductResearch(store, fake.Fn(), request);
            Expect(!outcome.ok, "a non-English question does not report ok");
            Expect(!outcome.errorEn.empty(), "the refusal states a reason");
            Expect(outcome.state.empty(), "a refusal records no session state");
            Expect(fake.calls.empty(), "no CLI is dispatched for a non-English question");
            Expect(store.LoadResearchSessions(kProject).empty(),
                   "no research session is recorded for a non-English question");
            Expect(store.LoadResearchFindings(kProject).empty(),
                   "no research finding is recorded for a non-English question");
        }
        // The question text must not appear anywhere in the durable store.
        std::string const bytes = ReadAllBytes(folder / "research.db");
        Expect(!bytes.empty(), "the store file was read");
        Expect(bytes.find(nonEnglish) == std::string::npos,
               "the non-English question never appears in the store");
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }

    // ------------------------------------------------------------------
    // 4d. The production dispatcher with no detections: every canonical key is
    // unavailable and an unknown key is refused. No CLI is launched.
    // ------------------------------------------------------------------
    void DispatcherUnavailableWithoutDetection()
    {
        ResearchCliTargets targets;
        targets.projectRoot = L"C:/Projects/Research";
        targets.executionDirectory = L"C:/Projects/Research";
        targets.projectId = kProject;

        auto const dispatch = MakeCliResearchDispatcher(targets);
        for (char const* key : kResearchCliKeys)
        {
            auto const result = dispatch(key, "A test prompt.");
            Expect(!result.ok, std::string(key) + ": no turn is reported without a detection");
            Expect(result.unavailable, std::string(key) + ": a missing detection is unavailable");
            Expect(!result.errorEn.empty(), std::string(key) + ": the unavailability states a reason");
            Expect(result.output.empty(), std::string(key) + ": no output is fabricated");
        }

        auto const unknown = dispatch("not-a-cli", "A test prompt.");
        Expect(!unknown.ok, "an unknown CLI key does not report ok");
        Expect(!unknown.unavailable, "an unknown CLI key is a refusal, not an unavailable CLI");
        Expect(!unknown.errorEn.empty(), "an unknown CLI key states a reason");
        Expect(unknown.output.empty(), "an unknown CLI key fabricates no output");
    }

    // ------------------------------------------------------------------
    // 4e. The production dispatcher's readiness projection: a non-READY or
    // unpinned detection is unavailable and never launches. No CLI is launched.
    // ------------------------------------------------------------------
    void DispatcherReadinessProjection()
    {
        ResearchCliTargets targets;
        targets.projectRoot = L"C:/Projects/Research";
        targets.executionDirectory = L"C:/Projects/Research";
        targets.projectId = kProject;

        targets.detections[0] = mayasaba::gateway::Detection{};
        targets.detections[0]->cli = mayasaba::gateway::Cli::Hermes;
        targets.detections[0]->readiness = mayasaba::gateway::Readiness::Missing;
        targets.detections[0]->reason = L"The hermes executable was not found on PATH.";

        targets.detections[1] = mayasaba::gateway::Detection{};
        targets.detections[1]->cli = mayasaba::gateway::Cli::KiloCode;
        targets.detections[1]->readiness = mayasaba::gateway::Readiness::Ready;
        // READY with no pinned identity: still unresolved, so still unavailable.

        targets.detections[2] = mayasaba::gateway::Detection{};
        targets.detections[2]->cli = mayasaba::gateway::Cli::ClaudeCode;
        targets.detections[2]->readiness = mayasaba::gateway::Readiness::Checking;
        // No reason supplied: the readiness text alone must still be reported.

        auto const dispatch = MakeCliResearchDispatcher(targets);

        auto const missing = dispatch("hermes", "A test prompt.");
        Expect(!missing.ok && missing.unavailable, "a MISSING CLI is unavailable");
        Expect(missing.errorEn.find("MISSING") != std::string::npos,
               "the observed readiness is named");
        Expect(missing.errorEn.find("not found on PATH") != std::string::npos,
               "the detection's own reason is carried");
        Expect(missing.output.empty(), "no output is fabricated for a MISSING CLI");

        auto const unpinned = dispatch("kilo-code", "A test prompt.");
        Expect(!unpinned.ok && unpinned.unavailable, "a READY CLI without a pinned identity is unavailable");
        Expect(unpinned.errorEn.find("pinned") != std::string::npos, "the missing pin is named");

        auto const checking = dispatch("claude-code", "A test prompt.");
        Expect(!checking.ok && checking.unavailable, "a CHECKING CLI is unavailable");
        Expect(checking.errorEn.find("CHECKING") != std::string::npos,
               "an unset reason still reports the observed readiness");
    }

    // ------------------------------------------------------------------
    // 3a. Prompt isolation: each CLI gets the question and no peer output.
    // ------------------------------------------------------------------
    void PromptIsolation()
    {
        auto const folder = FreshFolder("research-engine-prompts");
        {
            Storage store(folder / "research.db");
            store.BindProject(kProject, "Research", "C:/Projects/Research");

            FakeDispatcher fake;
            fake.outputs["hermes"] = Block("The answer is in the document.", {});
            fake.outputs["kilo-code"] = Block("The value is recorded in the file.", {});
            fake.outputs["claude-code"] = Block("The question is answered in the table.", {});

            auto const outcome = ConductResearch(store, fake.Fn(), Request("session-prompts"));
            Expect(outcome.state == "COMPLETE", "the prompt run is complete");
            Expect(fake.calls.size() == 3, "each CLI is dispatched once");

            for (auto const& [cliKey, prompt] : fake.calls)
            {
                Expect(prompt.find(kQuestion) != std::string::npos,
                       cliKey + "'s prompt contains the frozen question");
                for (auto const& [otherKey, otherOutput] : fake.outputs)
                {
                    if (otherKey == cliKey) continue;
                    Expect(prompt.find(otherOutput) == std::string::npos,
                           cliKey + "'s prompt contains no output from " + otherKey);
                }
            }

            // Prompts differ only by the CLI name: normalize each name and
            // compare.
            std::string baseline;
            for (auto const& [cliKey, prompt] : fake.calls)
            {
                std::string normalized = prompt;
                for (char const* key : kResearchCliKeys)
                {
                    std::string const token(key);
                    std::size_t pos = 0;
                    while ((pos = normalized.find(token, pos)) != std::string::npos)
                    {
                        normalized.replace(pos, token.size(), "<cli>");
                        pos += 5;
                    }
                }
                if (baseline.empty()) baseline = normalized;
                else Expect(normalized == baseline,
                            "the " + cliKey + " prompt differs from its peers only by the CLI name");
            }
        }
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }

    // ------------------------------------------------------------------
    // 5. Unauthorized: refusal before anything is written.
    // ------------------------------------------------------------------
    void UnauthorizedRefused()
    {
        auto const folder = FreshFolder("research-engine-unauthorized");
        {
            Storage store(folder / "research.db");
            store.BindProject(kProject, "Research", "C:/Projects/Research");

            FakeDispatcher fake;
            fake.outputs["hermes"] = Block("The answer is in the document.", {});
            fake.outputs["kilo-code"] = Block("The value is recorded in the file.", {});
            fake.outputs["claude-code"] = Block("The question is answered in the table.", {});

            auto const outcome =
                ConductResearch(store, fake.Fn(), Request("session-unauthorized", false));
            Expect(!outcome.ok, "an unauthorized request is refused");
            Expect(!outcome.errorEn.empty(), "the refusal states a reason");
            Expect(outcome.state.empty(), "a refusal records no session state");
            Expect(fake.calls.empty(), "nothing is dispatched when research is not authorized");
            Expect(store.LoadResearchSessions(kProject).empty(),
                   "no research session is recorded for a refusal");
            Expect(store.LoadResearchFindings(kProject).empty(),
                   "no research finding is recorded for a refusal");
        }
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }

    // ------------------------------------------------------------------
    // 6. Round-trip and projection over the durable records.
    // ------------------------------------------------------------------
    void RoundTripProjection()
    {
        auto const folder = FreshFolder("research-engine-projection");
        {
            Storage store(folder / "research.db");
            store.BindProject(kProject, "Research", "C:/Projects/Research");

            FakeDispatcher fake;
            fake.outputs["hermes"] = Block("The answer is in the document.",
                                           { SourceLine("repository", "Project document",
                                                        "docs/hermes.md", "2026-12-10T08:05:00Z") });
            fake.outputs["kilo-code"] = Block("The value is recorded in the file.",
                                             { SourceLine("web", "Project document",
                                                          "https://example.test/kilo", "2026-12-10T09:05:00Z") });
            fake.outputs["claude-code"] = Block("The question is answered in the table.",
                                               { SourceLine("document", "Project document",
                                                            "C:/Docs/claude.pdf", "-") });

            auto const outcome = ConductResearch(store, fake.Fn(), Request("session-projection"));
            Expect(outcome.state == "COMPLETE", "the round-trip run is complete");

            mayasaba::ui::ResearchViewerInputs inputs;
            inputs.projectId = kProject;
            inputs.sessions = store.LoadResearchSessions(kProject);
            inputs.findings = store.LoadResearchFindings(kProject);
            auto const projection = mayasaba::ui::ProjectResearchViewer(inputs);

            Expect(projection.groups.size() == 1, "one question group is projected");
            if (projection.groups.size() == 1)
            {
                auto const& group = projection.groups[0];
                Expect(group.questionEn == kQuestion, "the group carries the frozen question");
                Expect(group.sessionState == "COMPLETE", "the group carries the session state");
                Expect(group.missingParticipants.empty(), "no participant is missing");
                Expect(group.silentParticipants.empty(), "no participant is silent");

                std::set<std::string> producing;
                for (auto const& claim : group.claims)
                    for (auto const& cli : claim.producingClis) producing.insert(cli);
                Expect(producing.size() == 3,
                       "the projection attributes the group to all three producing CLIs");
            }
        }
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }

    // ------------------------------------------------------------------
    // 7. Durable prompt path: every CLI is invoked only after its MCF
    // operation receipt is committed, and the reply is admitted before the
    // outbox is acknowledged.
    // ------------------------------------------------------------------
    void DurablePromptReceiptBeforeDispatch()
    {
        auto const folder = FreshFolder("research-engine-durable");
        {
            Storage store(folder / "research.db");
            store.BindProject(kProject, "Research", "C:/Projects/Research");

            std::string const sessionId = "session-durable";
            FakeDispatcher fake;
            fake.store = &store;
            fake.projectId = kProject;
            fake.sessionId = sessionId;
            fake.requireDurableReceipt = true;
            fake.outputs["hermes"] = Block("The answer is in the document.", {});
            fake.outputs["kilo-code"] = Block("The value is recorded in the file.", {});
            fake.outputs["claude-code"] = Block("The question is answered in the table.", {});

            auto const outcome = ConductResearch(store, fake.Fn(), Request(sessionId));
            Expect(outcome.state == "COMPLETE", "the durable run is complete");
            Expect(fake.receiptObservedBeforeEveryCall,
                   "every CLI was invoked only after its prompt receipt was committed");
            Expect(outcome.dispatches.size() == 3, "three durable dispatches are reported");
            for (auto const& recorded : outcome.dispatches)
            {
                Expect(recorded.delivered, recorded.cliKey + ": the dispatch is delivered");
                Expect(!recorded.deadLettered, recorded.cliKey + ": the dispatch is not dead-lettered");

                auto const outbox = store.LoadMcfOutboxEnvelope(recorded.envelopeId);
                Expect(outbox.has_value(), recorded.cliKey + ": the outbox envelope exists");
                if (outbox)
                {
                    Expect(outbox->ackState == "ACKNOWLEDGED",
                           recorded.cliKey + ": the outbox envelope is acknowledged");
                    Expect(outbox->envelope.payloadType == "ResearchPrompt",
                           recorded.cliKey + ": the outbox record is typed as a research prompt");
                    Expect(outbox->envelope.payload.find(kQuestion) != std::string::npos,
                           recorded.cliKey + ": the durable payload carries the exact question");
                    Expect(outbox->sessionId == sessionId,
                           recorded.cliKey + ": the outbox record names the session");
                }

                Expect(!recorded.responseEnvelopeId.empty(),
                       recorded.cliKey + ": the admitted reply has an identity");
                auto const inbox = store.LoadMcfInboxReceipt(recorded.responseEnvelopeId);
                Expect(inbox.has_value(), recorded.cliKey + ": the reply is admitted to the inbox");

                auto const receipt = store.ReceiptForOperation(recorded.operationId);
                Expect(receipt.has_value() &&
                           receipt->resultKind == mayasaba::delivery::ResultKind::Committed,
                       recorded.cliKey + ": the operation receipt is COMMITTED");
                auto const attempts = store.LoadMcfOutboxAttempts(recorded.envelopeId);
                Expect(attempts.size() == 1,
                       recorded.cliKey + ": exactly one attempt was recorded, not an automatic retry");
            }
        }
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }

    // ------------------------------------------------------------------
    // 8. A failed CLI invocation is recorded once and dead-lettered, never
    // retried automatically.
    // ------------------------------------------------------------------
    void FailedDispatchDeadLettersOnce()
    {
        auto const folder = FreshFolder("research-engine-failed-dispatch");
        {
            Storage store(folder / "research.db");
            store.BindProject(kProject, "Research", "C:/Projects/Research");

            std::string const sessionId = "session-failed";
            FakeDispatcher fake;
            // kilo-code is absent: the fake reports a failed dispatch.
            fake.outputs["hermes"] = Block("The answer is in the document.", {});
            fake.outputs["claude-code"] = Block("The question is answered in the table.", {});

            auto const outcome = ConductResearch(store, fake.Fn(), Request(sessionId));
            Expect(outcome.state == "PARTIAL", "two findings make the session PARTIAL");
            Expect(outcome.failedClis.size() == 1 && outcome.failedClis[0] == "kilo-code",
                   "the failed CLI is named");
            Expect(CallCount(fake, "kilo-code") == 1,
                   "a failed CLI invocation is not retried automatically");

            bool recorded = false;
            for (auto const& dispatchRecord : outcome.dispatches)
            {
                if (dispatchRecord.cliKey != "kilo-code") continue;
                recorded = true;
                Expect(dispatchRecord.deadLettered, "the failed prompt is dead-lettered");
                auto const outbox = store.LoadMcfOutboxEnvelope(dispatchRecord.envelopeId);
                Expect(outbox.has_value() && outbox->ackState == "DEAD_LETTERED",
                       "the durable outbox row records the dead letter");
            }
            Expect(recorded, "the failed CLI has a dispatch record");
            Expect(store.LoadMcfDeadLetters(kProject).size() == 1,
                   "exactly one dead letter records the failed prompt");
            Expect(store.LoadResearchFindings(kProject, sessionId).size() == 2,
                   "only the two usable findings are persisted");
        }
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }

    // ------------------------------------------------------------------
    // 9. An unavailable CLI is named unavailable, not failed, and its usable
    // answer is delivered rather than dead-lettered.
    // ------------------------------------------------------------------
    void UnavailableLeavesDeadLetter()
    {
        auto const folder = FreshFolder("research-engine-unavailable-dispatch");
        {
            Storage store(folder / "research.db");
            store.BindProject(kProject, "Research", "C:/Projects/Research");

            FakeDispatcher fake;
            fake.outputs["hermes"] = Block("The answer is in the document.", {});
            fake.outputs["kilo-code"] = Unavailable("The question is not in the document.");
            fake.outputs["claude-code"] = Block("The question is answered in the table.", {});

            auto const outcome = ConductResearch(store, fake.Fn(), Request("session-unavailable"));
            Expect(outcome.state == "PARTIAL", "two findings make the session PARTIAL");
            Expect(outcome.unavailableClis.size() == 1 && outcome.unavailableClis[0] == "kilo-code",
                   "the unavailable CLI is named");
            Expect(outcome.failedClis.empty(), "an unavailable answer is not a failed CLI");
            bool reasonRecorded = false;
            for (auto const& reason : outcome.failureReasonsEn)
                if (reason.find("unavailable") != std::string::npos) reasonRecorded = true;
            Expect(reasonRecorded, "the unavailability reason is recorded");

            // An unavailable answer is a usable reply: it is delivered and
            // acknowledged, and recorded as unavailable rather than failed.
            bool delivered = false;
            for (auto const& dispatchRecord : outcome.dispatches)
                if (dispatchRecord.cliKey == "kilo-code") delivered = dispatchRecord.delivered;
            Expect(delivered, "the unavailable answer's prompt is delivered, not dead-lettered");
        }
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }

    // ------------------------------------------------------------------
    // 10. A project identity that is not a canonical UUID is refused before
    // anything is written or dispatched.
    // ------------------------------------------------------------------
    void NonUuidProjectRefused()
    {
        auto const folder = FreshFolder("research-engine-non-uuid");
        {
            Storage store(folder / "research.db");
            store.BindProject(kProject, "Research", "C:/Projects/Research");

            FakeDispatcher fake;
            for (char const* key : kResearchCliKeys)
                fake.outputs[key] = Block("The answer is in the document.", {});

            ResearchRequest request = Request("session-non-uuid");
            request.projectId = "project-research-engine";
            auto const outcome = ConductResearch(store, fake.Fn(), request);
            Expect(!outcome.ok, "a non-UUID project identity is refused");
            Expect(outcome.errorEn.find("UUID") != std::string::npos,
                   "the refusal names the required identity");
            Expect(fake.calls.empty(), "nothing is dispatched without a durable MCF identity");
            Expect(store.LoadResearchSessions(kProject).empty(),
                   "no research session is recorded for the refusal");
            Expect(store.LoadResearchFindings(kProject).empty(),
                   "no research finding is recorded for the refusal");
        }
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }

    // ------------------------------------------------------------------
    // 11. A repeated session identity is refused and does not downgrade the
    // completed record.
    // ------------------------------------------------------------------
    void RepeatedSessionRefused()
    {
        auto const folder = FreshFolder("research-engine-repeated");
        {
            Storage store(folder / "research.db");
            store.BindProject(kProject, "Research", "C:/Projects/Research");

            FakeDispatcher first;
            for (char const* key : kResearchCliKeys)
                first.outputs[key] = Block("The answer is in the document.", {});
            auto const completed = ConductResearch(store, first.Fn(), Request("session-repeated"));
            Expect(completed.state == "COMPLETE", "the first run is complete");

            FakeDispatcher second;
            for (char const* key : kResearchCliKeys)
                second.outputs[key] = Block("The answer is in the document.", {});
            auto const repeated = ConductResearch(store, second.Fn(), Request("session-repeated"));
            Expect(!repeated.ok, "a repeated session is refused");
            Expect(repeated.errorEn.find("already recorded") != std::string::npos,
                   "the refusal says the session is already recorded");
            Expect(second.calls.empty(), "a repeated session dispatches nothing");

            auto const sessions = store.LoadResearchSessions(kProject);
            Expect(sessions.size() == 1 && sessions[0].state == "COMPLETE",
                   "the completed session record is not downgraded");
        }
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }

    // ------------------------------------------------------------------
    // 12. A CLI that says it fetched a page earns no verification by itself.
    // ------------------------------------------------------------------
    void CliReportedFetchStaysUnverified()
    {
        auto const folder = FreshFolder("research-engine-cli-fetch");
        {
            Storage store(folder / "research.db");
            store.BindProject(kProject, "Research", "C:/Projects/Research");

            FakeDispatcher fake;
            fake.outputs["hermes"] = Block(
                "The page states the retention period.",
                { SourceLineWithHash("web-fetched-page", "Retention page",
                                     "https://example.test/retention", std::string(64, 'a'),
                                     "2026-12-16T01:00:00Z") });
            fake.outputs["kilo-code"] = Block("The value is recorded in the file.", {});
            fake.outputs["claude-code"] = Block("The question is answered in the table.", {});

            auto const outcome = ConductResearch(store, fake.Fn(), Request("session-cli-fetch"));
            Expect(outcome.verifiedSources == 0,
                   "a CLI's own fetched-page claim verifies no citation");
            auto const findings = store.LoadResearchFindings(kProject, "session-cli-fetch");
            for (auto const& finding : findings)
            {
                Expect(finding.verificationState == "UNVERIFIED",
                       "no finding is VERIFIED without controller-observed fetch evidence");
                for (auto const& source : finding.sources)
                    Expect(!source.verified, "a CLI-reported URL or hash stays unverified");
            }
        }
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }

    // ------------------------------------------------------------------
    // 13. Only a matching controller-observed fetched page verifies, and a
    // finding is VERIFIED only when all of its sources are.
    // ------------------------------------------------------------------
    void ControllerObservedFetchVerifies()
    {
        auto const folder = FreshFolder("research-engine-observed-fetch");
        std::string const sha = std::string(64, 'a');
        {
            Storage store(folder / "research.db");
            store.BindProject(kProject, "Research", "C:/Projects/Research");

            // (a) One of two citations matches the observation: that citation
            // is verified but the finding is not.
            {
                FakeDispatcher fake;
                fake.outputs["hermes"] = Block(
                    "The page states the retention period.",
                    { SourceLineWithHash("web-fetched-page", "Retention page",
                                         "https://example.test/retention", sha,
                                         "2026-12-16T01:00:00Z"),
                      SourceLineWithHash("web-fetched-page", "Other page",
                                         "https://example.test/other", std::string(64, 'b'), "-") });
                fake.outputs["kilo-code"] = Block("The value is recorded in the file.", {});
                fake.outputs["claude-code"] = Block("The question is answered in the table.", {});

                ResearchRequest request = Request("session-observed-partial");
                request.observedToolEvents.push_back(FetchEvent("https://example.test/retention", sha));
                auto const outcome = ConductResearch(store, fake.Fn(), request);
                Expect(outcome.verifiedSources == 1,
                       "only the citation with matching observed fetch evidence is verified");
                auto const findings = store.LoadResearchFindings(kProject, "session-observed-partial");
                bool sawHermes = false;
                for (auto const& finding : findings)
                {
                    if (finding.producingCli != "hermes") continue;
                    sawHermes = true;
                    Expect(finding.verificationState == "UNVERIFIED",
                           "a partly verified finding stays UNVERIFIED");
                    std::size_t verified = 0;
                    for (auto const& source : finding.sources)
                        if (source.verified) ++verified;
                    Expect(verified == 1, "exactly one citation is verified");
                }
                Expect(sawHermes, "the hermes finding is recorded");
            }

            // (b) Every source of the finding matches: it is VERIFIED.
            {
                FakeDispatcher fake;
                fake.outputs["hermes"] = Block(
                    "The page states the retention period.",
                    { SourceLineWithHash("web-fetched-page", "Retention page",
                                         "https://example.test/retention", sha,
                                         "2026-12-16T01:00:00Z") });
                fake.outputs["kilo-code"] = Block("The value is recorded in the file.", {});
                fake.outputs["claude-code"] = Block("The question is answered in the table.", {});

                ResearchRequest request = Request("session-observed-complete");
                request.observedToolEvents.push_back(FetchEvent("https://example.test/retention", sha));
                auto const outcome = ConductResearch(store, fake.Fn(), request);
                Expect(outcome.verifiedSources == 1, "the observed fetch verifies one citation");
                auto const findings = store.LoadResearchFindings(kProject, "session-observed-complete");
                bool sawHermes = false;
                for (auto const& finding : findings)
                    if (finding.producingCli == "hermes")
                    {
                        sawHermes = true;
                        Expect(finding.verificationState == "VERIFIED",
                               "a finding whose every source is observed is VERIFIED");
                    }
                Expect(sawHermes, "the hermes finding is recorded");
            }
        }
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }

    // ------------------------------------------------------------------
    // 14. A search snippet is never upgraded, even when the same URL was
    // fetched, and a mismatched digest does not verify.
    // ------------------------------------------------------------------
    void SnippetAndDigestRules()
    {
        auto const folder = FreshFolder("research-engine-snippet");
        std::string const sha = std::string(64, 'a');
        {
            Storage store(folder / "research.db");
            store.BindProject(kProject, "Research", "C:/Projects/Research");

            // A snippet citation whose URL was fetched: still not verified,
            // because the snippet is not the page.
            {
                FakeDispatcher fake;
                fake.outputs["hermes"] = Block(
                    "The search result suggests the retention period.",
                    { SourceLineWithHash("web-search-snippet", "Search result",
                                         "https://example.test/retention", "-", "-") });
                fake.outputs["kilo-code"] = Block("The value is recorded in the file.", {});
                fake.outputs["claude-code"] = Block("The question is answered in the table.", {});

                ResearchRequest request = Request("session-snippet");
                request.observedToolEvents.push_back(FetchEvent("https://example.test/retention", sha));
                auto const outcome = ConductResearch(store, fake.Fn(), request);
                Expect(outcome.verifiedSources == 0,
                       "a fetched URL does not upgrade a search snippet citation");
            }

            // A fetched-page citation whose recorded digest disagrees with the
            // observed content: not verified.
            {
                FakeDispatcher fake;
                fake.outputs["hermes"] = Block(
                    "The page states the retention period.",
                    { SourceLineWithHash("web-fetched-page", "Retention page",
                                         "https://example.test/retention", sha, "-") });
                fake.outputs["kilo-code"] = Block("The value is recorded in the file.", {});
                fake.outputs["claude-code"] = Block("The question is answered in the table.", {});

                ResearchRequest request = Request("session-digest-mismatch");
                request.observedToolEvents.push_back(
                    FetchEvent("https://example.test/retention", std::string(64, 'b')));
                auto const outcome = ConductResearch(store, fake.Fn(), request);
                Expect(outcome.verifiedSources == 0,
                       "a mismatched content digest verifies nothing");
            }

            // A snippet event never verifies, even for a fetched-page origin.
            {
                FakeDispatcher fake;
                fake.outputs["hermes"] = Block(
                    "The page states the retention period.",
                    { SourceLineWithHash("web-fetched-page", "Retention page",
                                         "https://example.test/retention", sha, "-") });
                fake.outputs["kilo-code"] = Block("The value is recorded in the file.", {});
                fake.outputs["claude-code"] = Block("The question is answered in the table.", {});

                ResearchRequest request = Request("session-snippet-event");
                request.observedToolEvents.push_back(
                    SnippetEvent("https://example.test/retention", "retention policy"));
                auto const outcome = ConductResearch(store, fake.Fn(), request);
                Expect(outcome.verifiedSources == 0,
                       "a search snippet event is not fetch evidence");
            }
        }
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }

    // ------------------------------------------------------------------
    // 15. The capability observation and the origin classification state the
    // protocol gap rather than implying web-tool coverage.
    // ------------------------------------------------------------------
    void CapabilityObservationAndOriginClassification()
    {
        auto const observation = ObserveNativeWebToolProtocol();
        Expect(observation.clis.size() == 3, "all three CLIs have a protocol observation");
        Expect(observation.clis[0].cliKey == "hermes" && observation.clis[0].searchEventsExposed &&
                   observation.clis[0].fetchEventsExposed,
               "Hermes stream-json exposes search and fetch events");
        Expect(!observation.clis[1].searchEventsExposed && !observation.clis[1].fetchEventsExposed,
               "Kilo Code exposes no web-tool event in the invoked format");
        Expect(!observation.clis[2].searchEventsExposed && !observation.clis[2].fetchEventsExposed,
               "Claude Code exposes no web-tool event in the invoked format");
        Expect(!observation.searchEventsExposed && !observation.fetchEventsExposed,
               "a partial exposure is not rounded up to an all-three capability");
        Expect(observation.clis[1].reasonEn.find("no native tool-result event shape") !=
                   std::string::npos,
               "Kilo Code's unestablished event shape is named precisely");
        Expect(observation.clis[2].reasonEn.find("--output-format json") != std::string::npos,
               "Claude Code's invoked format is named as the reason");
        Expect(observation.reasonEn.find("hermes") != std::string::npos &&
                   observation.reasonEn.find("kilo-code") != std::string::npos &&
                   observation.reasonEn.find("claude-code") != std::string::npos,
               "the aggregate reason names every CLI");
        Expect(observation.reasonEn.find("verified only by a controller-observed") !=
                   std::string::npos,
               "the consequence for verification is stated");

        using mayasaba::research::ClassifyResearchSourceOrigin;
        using mayasaba::research::ResearchSourceRetrieval;
        Expect(ClassifyResearchSourceOrigin("web-search-snippet") ==
                   ResearchSourceRetrieval::SearchSnippet,
               "a snippet origin is classified as a snippet");
        Expect(ClassifyResearchSourceOrigin("Web-Fetched-Page") ==
                   ResearchSourceRetrieval::FetchedPage,
               "classification is case-insensitive");
        Expect(ClassifyResearchSourceOrigin("web") == ResearchSourceRetrieval::Unspecified,
               "the older generic web origin names no retrieval kind");
        Expect(ClassifyResearchSourceOrigin("repository") == ResearchSourceRetrieval::Unspecified,
               "a local origin names no web retrieval kind");
    }

    // ------------------------------------------------------------------
    // 16. A legacy storage key resolves through the project record to the
    // canonical domain UUID for MCF identity; the legacy key is never the
    // transport identity, while the research record keeps the caller's key.
    // ------------------------------------------------------------------
    void LegacyProjectKeyResolvesDomainIdentity()
    {
        auto const folder = FreshFolder("research-engine-legacy-domain");
        {
            Storage store(folder / "research.db");
            std::string const legacyKey = "legacy-project-key";
            store.BindProject(legacyKey, "Research", "C:/Projects/Research");
            auto const project = store.Project(legacyKey);
            Expect(project.has_value(), "the legacy project record is readable");
            std::string const domainId = project ? project->domainId : std::string{};
            Expect(mayasaba::canonical::IsCanonicalUuid(domainId),
                   "the project record carries a canonical domain identity");
            Expect(domainId != legacyKey, "the domain identity is not the legacy key");

            FakeDispatcher fake;
            for (char const* key : kResearchCliKeys)
                fake.outputs[key] = Block("The answer is in the document.", {});

            ResearchRequest request = Request("session-legacy-domain");
            request.projectId = legacyKey;
            auto const outcome = ConductResearch(store, fake.Fn(), request);
            Expect(outcome.state == "COMPLETE", "research conducts for a legacy-keyed project");
            for (auto const& recorded : outcome.dispatches)
            {
                auto const outbox = store.LoadMcfOutboxEnvelope(recorded.envelopeId);
                Expect(outbox.has_value(), "the outbox record exists");
                if (outbox)
                    Expect(outbox->envelope.projectId == domainId,
                           "MCF names the project's domain UUID, never the legacy key");
            }
            Expect(store.LoadResearchSessions(legacyKey).size() == 1,
                   "the research record keeps the caller's project identity");
        }
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }

    // ------------------------------------------------------------------
    // 17. Native web-tool events are read from RECORDED Hermes stream-json
    // records, and no event is invented for a format that exposes none.
    // ------------------------------------------------------------------
    void AdapterNativeWebToolEvents()
    {
        using mayasaba::adapters::NativeWebToolEventKind;
        using mayasaba::adapters::ParseCliOutput;
        using mayasaba::gateway::Cli;

        std::string const page = "The retention period is thirty days.";
        std::string const pageSha = mayasaba::Sha256Hex(page).value_or(std::string{});
        Expect(pageSha.size() == 64, "the fixture page digest is computed");

        std::string const searchPayload =
            "{\"success\":true,\"data\":{\"web\":[{\"title\":\"Retention\","
            "\"url\":\"https://example.test/retention\",\"description\":\"A snippet\","
            "\"position\":1}]}}";
        std::string const extractPayload =
            "{\"results\":[{\"url\":\"https://example.test/retention\","
            "\"title\":\"Retention\",\"content\":" + JsonString(page) + "}]}";

        // One record per line, exactly the shapes StreamJsonEmitter writes.
        std::string stream;
        stream += "{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"sess-native\",\"timestamp\":1766000000000}\n";
        stream += "{\"type\":\"tool_use\",\"name\":\"web_search\",\"tool_call_id\":\"call-search-1\",\"input\":{\"query\":\"retention policy\",\"limit\":5},\"timestamp\":1766000001000}\n";
        stream += "{\"type\":\"tool_result\",\"name\":\"web_search\",\"tool_call_id\":\"call-search-1\",\"output\":" +
            JsonString(searchPayload) + ",\"duration_ms\":12,\"is_error\":false,\"timestamp\":1766000002000}\n";
        stream += "{\"type\":\"tool_use\",\"name\":\"web_extract\",\"tool_call_id\":\"call-extract-1\",\"input\":{\"urls\":[\"https://example.test/retention\"]},\"timestamp\":1766000003000}\n";
        stream += "{\"type\":\"tool_result\",\"name\":\"web_extract\",\"tool_call_id\":\"call-extract-1\",\"output\":" +
            JsonString(extractPayload) + ",\"duration_ms\":40,\"is_error\":false,\"timestamp\":1766000004000}\n";
        stream += "{\"type\":\"text\",\"text\":\"The page states the retention period.\",\"timestamp\":1766000005000}\n";
        stream += "{\"type\":\"result\",\"session_id\":\"sess-native\",\"exit_code\":0,\"text\":\"The page states the retention period.\",\"timestamp\":1766000006000}\n";

        auto const outcome = ParseCliOutput(Cli::Hermes, stream, "", 0);
        Expect(outcome.ok, "hermes: the fixture turn parses");
        Expect(outcome.responseText == "The page states the retention period.",
               "hermes: the reply text is unchanged by event parsing");
        Expect(outcome.observedSessionRef == "sess-native", "hermes: the session reference is read");
        Expect(outcome.nativeWebTools.searchEventsExposed,
               "hermes: stream-json can expose search events");
        Expect(outcome.nativeWebTools.fetchEventsExposed,
               "hermes: stream-json can expose fetch events");
        Expect(outcome.webToolEvents.size() == 2,
               "hermes: one search and one fetch event are recorded");

        bool sawSearch = false;
        bool sawFetch = false;
        for (auto const& event : outcome.webToolEvents)
        {
            if (event.kind == NativeWebToolEventKind::SearchSnippet)
            {
                sawSearch = true;
                Expect(event.url == "https://example.test/retention",
                       "search: the result URL is recorded");
                Expect(event.query == "retention policy",
                       "search: the query is paired from its tool_use record");
                Expect(event.contentSha256.empty(), "search: a snippet carries no content digest");
                Expect(event.nativeToolResultId == "call-search-1",
                       "search: the native result id is recorded");
                Expect(!event.observedAtUtc.empty(), "search: the record's timestamp is carried");
            }
            else
            {
                sawFetch = true;
                Expect(event.url == "https://example.test/retention",
                       "fetch: the fetched URL is recorded");
                Expect(event.contentSha256 == pageSha,
                       "fetch: the digest is of the observed content");
                Expect(event.contentBytes == page.size(),
                       "fetch: the hashed byte count is recorded");
                Expect(event.nativeToolResultId == "call-extract-1",
                       "fetch: the native result id is recorded");
                Expect(!event.observedAtUtc.empty(), "fetch: the record's timestamp is carried");
            }
        }
        Expect(sawSearch && sawFetch, "hermes: both event kinds are present");

        // A tool result that is not readable JSON -- the CLI caps tool output,
        // so a large page can arrive truncated -- yields no event and is counted.
        {
            std::string line = "{\"type\":\"tool_result\",\"name\":\"web_extract\",\"tool_call_id\":\"call-extract-2\",\"output\":" +
                JsonString(extractPayload.substr(0, 24)) + ",\"is_error\":false}\n";
            auto const partial = ParseCliOutput(Cli::Hermes, line, "", 0);
            Expect(partial.webToolEvents.empty(),
                   "hermes: an unreadable tool result produces no event");
            Expect(partial.nativeWebTools.resultsUnreadable == 1,
                   "hermes: an unreadable tool result is counted, not dropped silently");
        }

        // An errored tool result is a failure record, not an observation.
        {
            std::string line = "{\"type\":\"tool_result\",\"name\":\"web_extract\",\"tool_call_id\":\"call-extract-3\",\"output\":" +
                JsonString(extractPayload) + ",\"is_error\":true}\n";
            auto const failed = ParseCliOutput(Cli::Hermes, line, "", 0);
            Expect(failed.webToolEvents.empty(), "hermes: an errored tool result produces no event");
        }

        // The retained event list is bounded.
        {
            std::string many = "{\"success\":true,\"data\":{\"web\":[";
            for (int i = 0; i < 20; ++i)
            {
                if (i) many += ",";
                many += "{\"url\":\"https://example.test/page" + std::to_string(i) + "\"}";
            }
            many += "]}}";
            std::string const line = "{\"type\":\"tool_result\",\"name\":\"web_search\",\"tool_call_id\":\"call-many\",\"output\":" +
                JsonString(many) + ",\"is_error\":false}\n";
            auto const bounded = ParseCliOutput(Cli::Hermes, line, "", 0);
            Expect(bounded.webToolEvents.size() == mayasaba::adapters::kMaxNativeWebToolEvents,
                   "hermes: the retained event list is bounded");
            Expect(bounded.nativeWebTools.eventsDroppedAtBound == 4,
                   "hermes: events beyond the bound are counted");
        }

        // Kilo Code's invoked format: no events, and the reason is precise.
        {
            auto const kilo = ParseCliOutput(Cli::KiloCode,
                "{\"type\":\"text\",\"sessionID\":\"sess-k\",\"part\":{\"type\":\"text\",\"text\":\"The answer.\"}}\n",
                "", 0);
            Expect(kilo.ok, "kilo: the text record still parses");
            Expect(kilo.webToolEvents.empty(), "kilo: no web-tool event is invented");
            Expect(!kilo.nativeWebTools.searchEventsExposed && !kilo.nativeWebTools.fetchEventsExposed,
                   "kilo: neither event kind is claimed");
            Expect(kilo.nativeWebTools.reasonEn.find("no native tool-result event shape") !=
                       std::string::npos,
                   "kilo: the unestablished event shape is named");
        }

        // Claude Code's invoked format: one result object, no per-tool events.
        {
            auto const claude = ParseCliOutput(Cli::ClaudeCode,
                "{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,"
                "\"result\":\"The answer.\",\"session_id\":\"sess-c\"}\n", "", 0);
            Expect(claude.ok, "claude: the result object still parses");
            Expect(claude.webToolEvents.empty(), "claude: no web-tool event is invented");
            Expect(!claude.nativeWebTools.searchEventsExposed && !claude.nativeWebTools.fetchEventsExposed,
                   "claude: neither event kind is claimed");
            Expect(claude.nativeWebTools.reasonEn.find("--output-format json") !=
                       std::string::npos,
                   "claude: the invoked format is named as the reason");
        }
    }

    // ------------------------------------------------------------------
    // 18. A dispatch's own observed events verify only that CLI's citations.
    // ------------------------------------------------------------------
    void DispatchEventsVerifyOnlyTheirOwnCli()
    {
        auto const folder = FreshFolder("research-engine-dispatch-events");
        std::string const sha = std::string(64, 'a');
        std::string const url = "https://example.test/retention";
        {
            Storage store(folder / "research.db");
            store.BindProject(kProject, "Research", "C:/Projects/Research");

            {
                FakeDispatcher fake;
                fake.outputs["hermes"] = Block(
                    "The page states the retention period.",
                    { SourceLineWithHash("web-fetched-page", "Retention page", url, sha, "-") });
                fake.outputs["kilo-code"] = Block(
                    "The page states the retention period.",
                    { SourceLineWithHash("web-fetched-page", "Retention page", url, sha, "-") });
                fake.outputs["claude-code"] = Block("The question is answered in the table.", {});
                // Only Hermes observed the fetch.
                fake.toolEvents["hermes"] = { FetchEvent(url, sha) };

                auto const outcome =
                    ConductResearch(store, fake.Fn(), Request("session-dispatch-events"));
                Expect(outcome.state == "COMPLETE", "the dispatch-event run is complete");
                Expect(outcome.verifiedSources == 1,
                       "only the observing CLI's citation is verified");

                auto const findings =
                    store.LoadResearchFindings(kProject, "session-dispatch-events");
                for (auto const& finding : findings)
                {
                    if (finding.producingCli == "hermes")
                        Expect(finding.verificationState == "VERIFIED",
                               "hermes: its own observed fetch verifies its citation");
                    else if (finding.producingCli == "kilo-code")
                        Expect(finding.verificationState == "UNVERIFIED",
                               "kilo: another CLI's observation of the same URL verifies nothing");
                }
                for (auto const& record : outcome.dispatches)
                {
                    if (record.cliKey == "hermes")
                        Expect(record.observedToolEvents == 1,
                               "hermes: one native event is recorded on its dispatch");
                    else
                        Expect(record.observedToolEvents == 0,
                               record.cliKey + ": no native event is recorded");
                }
            }

            // A snippet event reported for a fetched-page citation is still a
            // snippet: it never verifies.
            {
                FakeDispatcher fake;
                fake.outputs["hermes"] = Block(
                    "The page states the retention period.",
                    { SourceLineWithHash("web-fetched-page", "Retention page", url, sha, "-") });
                fake.outputs["kilo-code"] = Block("The value is recorded in the file.", {});
                fake.outputs["claude-code"] = Block("The question is answered in the table.", {});
                fake.toolEvents["hermes"] = { SnippetEvent(url, "retention policy") };

                auto const outcome =
                    ConductResearch(store, fake.Fn(), Request("session-dispatch-snippet"));
                Expect(outcome.verifiedSources == 0,
                       "a dispatch snippet event never verifies a citation");
            }

            // A citation that recorded no digest cannot agree with the observed
            // content, so the URL match alone does not verify it.
            {
                FakeDispatcher fake;
                fake.outputs["hermes"] = Block(
                    "The page states the retention period.",
                    { SourceLine("web-fetched-page", "Retention page", url, "-") });
                fake.outputs["kilo-code"] = Block("The value is recorded in the file.", {});
                fake.outputs["claude-code"] = Block("The question is answered in the table.", {});
                fake.toolEvents["hermes"] = { FetchEvent(url, sha) };

                auto const outcome =
                    ConductResearch(store, fake.Fn(), Request("session-dispatch-no-digest"));
                Expect(outcome.verifiedSources == 0,
                       "a citation with no recorded digest is not verified by a URL match alone");
            }
        }
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }
}

int main()
{
    Run("1 complete run", &CompleteRun);
    Run("2 partial run", &PartialRun);
    Run("3 all unavailable", &AllUnavailable);
    Run("4 rejections", &Rejections);
    Run("4b non-English never stored", &NonEnglishNeverStored);
    Run("4c non-English question refused", &NonEnglishQuestionRefused);
    Run("4d dispatcher unavailable without detections", &DispatcherUnavailableWithoutDetection);
    Run("4e dispatcher readiness projection", &DispatcherReadinessProjection);
    Run("3a prompt isolation", &PromptIsolation);
    Run("5 unauthorized refusal", &UnauthorizedRefused);
    Run("6 round-trip and projection", &RoundTripProjection);
    Run("7 durable receipt before dispatch", &DurablePromptReceiptBeforeDispatch);
    Run("8 failed dispatch dead-letters once", &FailedDispatchDeadLettersOnce);
    Run("9 unavailable leaves a dead letter", &UnavailableLeavesDeadLetter);
    Run("10 non-UUID project refused", &NonUuidProjectRefused);
    Run("11 repeated session refused", &RepeatedSessionRefused);
    Run("12 CLI-reported fetch stays unverified", &CliReportedFetchStaysUnverified);
    Run("13 controller-observed fetch verifies", &ControllerObservedFetchVerifies);
    Run("14 snippet and digest rules", &SnippetAndDigestRules);
    Run("15 capability observation and origin classification",
        &CapabilityObservationAndOriginClassification);
    Run("16 legacy key resolves domain identity", &LegacyProjectKeyResolvesDomainIdentity);
    Run("17 adapter native web-tool events", &AdapterNativeWebToolEvents);
    Run("18 dispatch events verify only their own CLI", &DispatchEventsVerifyOnlyTheirOwnCli);

    std::cout << (g_failures == 0 ? "PASS" : "FAIL") << ": " << g_cases << " groups executed, "
              << g_checks << " checks, " << g_failures << " failure(s)\n";
    return g_failures == 0 ? 0 : 1;
}
