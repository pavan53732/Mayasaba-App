// Tests for the first slice of the UXE-08 Research Engine.
//
// These tests exercise the controller service, the pinned output grammar and
// the durable records it writes, against a REAL temporary Storage and a FAKE
// dispatcher. No CLI was launched, no network request was made, and no finding
// here was produced by a live agent. The dispatcher is where a CLI's own native
// web tools would run; in this test it returns fixed strings.
//
// Everything recorded here is UNVERIFIED by construction: the engine observed
// no fetch, so no citation is ever marked verified.

#include "../Mayasaba/ResearchEngine.h"
#include "../Mayasaba/ResearchCliDispatcher.h"
#include "../Mayasaba/ResearchViewerProjection.h"
#include "../Mayasaba/Storage.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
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

    constexpr char const* kProject = "project-research-engine";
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

    struct FakeDispatcher
    {
        std::map<std::string, std::string> outputs;
        std::vector<std::pair<std::string, std::string>> calls; // (cliKey, prompt)

        ResearchDispatcher Fn()
        {
            return [this](std::string const& cliKey, std::string const& prompt)
            {
                calls.emplace_back(cliKey, prompt);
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
                return dispatch;
            };
        }
    };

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

    std::cout << (g_failures == 0 ? "PASS" : "FAIL") << ": " << g_cases << " groups executed, "
              << g_checks << " checks, " << g_failures << " failure(s)\n";
    return g_failures == 0 ? 0 : 1;
}
