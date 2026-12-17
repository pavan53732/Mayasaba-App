// Tests for UXE-08: the research record and Source-linked Research Viewer
// projection.
//
// These tests exercise the durable record layer and the pure projection. They
// do NOT exercise research: the research engine does not exist, no CLI was
// launched, and no finding here was produced by a live agent. Every finding is
// a fixture written by this test.

#include "../Mayasaba/ResearchViewerProjection.h"
#include "../Mayasaba/Storage.h"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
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
    }

    using mayasaba::ResearchFindingStorageRecord;
    using mayasaba::ResearchSessionStorageRecord;
    using mayasaba::ResearchSourceCitation;
    using mayasaba::ui::ProjectResearchViewer;
    using mayasaba::ui::ResearchViewerInputs;
    using mayasaba::ui::ResearchViewerProjection;
    using mayasaba::ui::ResearchViewerQuestionGroup;

    constexpr char const* kProject = "project-research";

    ResearchSessionStorageRecord Session(std::vector<std::string> clis = { "hermes", "kilo-code", "claude-code" },
                                         std::string state = "COMPLETE")
    {
        ResearchSessionStorageRecord session;
        session.sessionId = "session-1";
        session.projectId = kProject;
        session.questionId = "question-1";
        session.questionEn = "Which retention policy applies to completed operation logs?";
        session.authorizedScopeDigest = "scope-digest-1";
        session.approvedEpoch = 4;
        session.contextDigest = "context-digest-1";
        session.participatingClis = std::move(clis);
        session.state = std::move(state);
        session.createdAtUtc = "2026-12-10T08:00:00.000Z";
        session.updatedAtUtc = "2026-12-10T08:10:00.000Z";
        return session;
    }

    ResearchSourceCitation Source(std::string origin, std::string sha, std::string path,
                                  bool verified = true, std::size_t start = 0, std::size_t end = 0)
    {
        ResearchSourceCitation citation;
        citation.title = "Retention policy source";
        citation.origin = std::move(origin);
        citation.pathOrUrl = std::move(path);
        citation.startLine = start;
        citation.endLine = end;
        citation.sha256 = std::move(sha);
        citation.verified = verified;
        citation.accessedAtUtc = "2026-12-10T08:05:00.000Z";
        return citation;
    }

    ResearchFindingStorageRecord Finding(std::string id, std::string cli, std::string claim,
                                        std::vector<ResearchSourceCitation> sources,
                                        std::string verification = "VERIFIED",
                                        std::string contradiction = "")
    {
        ResearchFindingStorageRecord finding;
        finding.findingId = std::move(id);
        finding.sessionId = "session-1";
        finding.projectId = kProject;
        finding.producingCli = std::move(cli);
        finding.claimEn = std::move(claim);
        finding.sources = std::move(sources);
        finding.freshnessUtc = "2026-12-10T08:05:00.000Z";
        finding.verificationState = std::move(verification);
        finding.contradictionFindingId = std::move(contradiction);
        finding.createdAtUtc = "2026-12-10T08:06:00.000Z";
        finding.updatedAtUtc = "2026-12-10T08:06:00.000Z";
        return finding;
    }

    // A stable textual form of everything the projection publishes, used to
    // compare two runs over reordered inputs.
    std::string Serialize(ResearchViewerProjection const& projection)
    {
        std::string out;
        out += projection.projectId + "|" + projection.summaryEn + "|" +
               (projection.complete ? "complete" : "incomplete") + "|" +
               (projection.truncated ? "truncated" : "whole") + "|" + projection.blockedReasonEn + "\n";
        for (auto const& orphan : projection.orphanedFindingIds) out += "orphan:" + orphan + "\n";
        for (auto const& group : projection.groups)
        {
            out += "group:" + group.sessionId + ":" + group.questionId + ":" + group.sessionState + "\n";
            for (auto const& cli : group.missingParticipants) out += "missing:" + cli + "\n";
            for (auto const& cli : group.silentParticipants) out += "silent:" + cli + "\n";
            for (auto const& claim : group.claims)
            {
                out += "claim:" + claim.claimEn + "|" + std::to_string(claim.independentSourceCount) +
                       "|" + (claim.supported ? "supported" : "unsupported") +
                       "|" + (claim.anyVerifiedSource ? "verified" : "unverified") + "|" +
                       claim.independenceNoteEn + "\n";
                for (auto const& cli : claim.producingClis) out += "  cli:" + cli + "\n";
                for (auto const& source : claim.sources)
                {
                    out += "  source:" + source.identity + "|" + (source.verified ? "verified" : "unverified") +
                           "|" + std::to_string(source.citationCount) + "|" +
                           (source.repeatedAcrossClis ? "repeated" : "single") + "\n";
                    for (auto const& cli : source.attributedClis) out += "    cited:" + cli + "\n";
                }
            }
            for (auto const& contradiction : group.contradictions)
                out += "contradiction:" + contradiction.leftFindingId + "<->" +
                       contradiction.rightFindingId + "|" + (contradiction.resolved ? "resolved" : "unresolved") +
                       "|" + contradiction.leftClaimEn + "|" + contradiction.rightClaimEn + "\n";
            out += "uncertainty:" + group.uncertaintyEn + "\n";
        }
        return out;
    }

    ResearchViewerProjection Project(std::vector<ResearchSessionStorageRecord> sessions,
                                     std::vector<ResearchFindingStorageRecord> findings)
    {
        ResearchViewerInputs inputs;
        inputs.projectId = kProject;
        inputs.sessions = std::move(sessions);
        inputs.findings = std::move(findings);
        return ProjectResearchViewer(inputs);
    }

    std::string Sha(char fill)
    {
        return std::string(64, fill);
    }

    // ------------------------------------------------------------------
    // 1. Three-CLI findings with distinct sources are independent.
    // ------------------------------------------------------------------
    void ThreeCliFindings()
    {
        std::vector<ResearchFindingStorageRecord> findings{
            Finding("f-hermes", "hermes", "Completed operation logs are reclaimed after 30 days.",
                    { Source("repository", Sha('a'), "docs/retention.md", true, 10, 12) }),
            Finding("f-kilo", "kilo-code", "Completed operation logs are reclaimed after 30 days.",
                    { Source("web", Sha('b'), "https://example.test/retention") }),
            Finding("f-claude", "claude-code", "Completed operation logs are reclaimed after 30 days.",
                    { Source("document", Sha('c'), "C:/Docs/retention.pdf") }),
        };
        auto const projection = Project({ Session() }, findings);
        Expect(projection.groups.size() == 1, "one question group is projected");
        if (projection.groups.size() != 1) return;
        auto const& group = projection.groups[0];
        Expect(group.claims.size() == 1, "three identical claims group into one claim");
        if (group.claims.size() != 1) return;
        auto const& claim = group.claims[0];
        Expect(claim.producingClis.size() == 3, "all three CLIs are attributed to the claim");
        Expect(claim.independentSourceCount == 3, "three distinct origin+hash sources count as three independent sources");
        Expect(claim.sources.size() == 3, "each independent source is listed once");
        Expect(claim.anyVerifiedSource, "a verified citation marks the source verified");
        Expect(claim.independenceNoteEn.find("distinct source") != std::string::npos,
               "the note states that each CLI cited a distinct source");
        Expect(group.missingParticipants.empty(), "a full three-CLI session has no missing participant");
    }

    // ------------------------------------------------------------------
    // 2. One CLI repeating another's source is not independent evidence.
    // ------------------------------------------------------------------
    void RepeatedSourceIsNotIndependent()
    {
        std::vector<ResearchFindingStorageRecord> findings{
            Finding("f-hermes", "hermes", "The policy lives in one document.",
                    { Source("repository", Sha('d'), "docs/policy.md") }),
            Finding("f-kilo", "kilo-code", "The policy lives in one document.",
                    { Source("repository", Sha('d'), "docs/policy.md") }),
        };
        auto const projection = Project({ Session({ "hermes", "kilo-code" }, "PARTIAL") }, findings);
        if (projection.groups.empty() || projection.groups[0].claims.empty()) { Expect(false, "claim group is present"); return; }
        auto const& claim = projection.groups[0].claims[0];
        Expect(claim.producingClis.size() == 2, "two CLIs asserted the claim");
        Expect(claim.independentSourceCount == 1,
               "same origin and content hash is ONE source, not two independent ones");
        Expect(claim.sources.size() == 1, "the repeated source is listed once");
        Expect(claim.sources[0].repeatedAcrossClis, "the source records that more than one CLI cited it");
        Expect(claim.sources[0].attributedClis.size() == 2, "both citing CLIs are attributed to the one source");
        Expect(claim.independenceNoteEn.find("not independent") != std::string::npos,
               "the note states plainly that agreement is not independent evidence");
    }

    // ------------------------------------------------------------------
    // 3. Contradictory findings are preserved side by side.
    // ------------------------------------------------------------------
    void ContradictionsPreserved()
    {
        std::vector<ResearchFindingStorageRecord> findings{
            Finding("f-a", "hermes", "The retention period is 30 days.", {}, "VERIFIED", "f-b"),
            Finding("f-b", "kilo-code", "The retention period is 365 days.", {}, "CONTRADICTED"),
        };
        auto const projection = Project({ Session() }, findings);
        if (projection.groups.empty()) { Expect(false, "a question group is present"); return; }
        auto const& group = projection.groups[0];
        Expect(group.claims.size() == 2, "both contradictory claims remain in the group");
        Expect(group.contradictions.size() == 1, "one contradiction pair is recorded");
        if (group.contradictions.size() != 1) return;
        Expect(group.contradictions[0].resolved, "a contradiction whose target exists is resolved as a pair");
        Expect(!group.contradictions[0].leftClaimEn.empty() && !group.contradictions[0].rightClaimEn.empty(),
               "both sides of the contradiction are shown");
        Expect(group.uncertaintyEn.find("contradiction") != std::string::npos,
               "remaining uncertainty states the contradiction");
    }

    // ------------------------------------------------------------------
    // 4. An unverified citation is never shown as verified.
    // ------------------------------------------------------------------
    void UnverifiedCitationStaysUnverified()
    {
        std::vector<ResearchFindingStorageRecord> findings{
            Finding("f-unverified", "claude-code", "A claim with an unchecked source.",
                    { Source("web", Sha('e'), "https://example.test/claim", false) }, "UNVERIFIED"),
        };
        auto const projection = Project({ Session({ "claude-code" }, "PARTIAL") }, findings);
        if (projection.groups.empty() || projection.groups[0].claims.empty()) { Expect(false, "claim group is present"); return; }
        auto const& group = projection.groups[0];
        auto const& claim = group.claims[0];
        if (claim.sources.empty()) { Expect(false, "the source is present"); return; }
        Expect(!claim.sources[0].verified, "an unverified citation is not shown as verified");
        Expect(!claim.anyVerifiedSource, "the claim has no verified source");
        Expect(!group.unverifiedSources.empty(), "the unverified source is stated");
        Expect(group.uncertaintyEn.find("not verified") != std::string::npos,
               "uncertainty states the unverified source");
    }

    // ------------------------------------------------------------------
    // 5. Project isolation: another project's records never appear.
    // ------------------------------------------------------------------
    void ProjectIsolation()
    {
        auto otherSession = Session();
        otherSession.sessionId = "session-other";
        otherSession.projectId = "project-other";
        auto otherFinding = Finding("f-other", "hermes", "Another project's claim.", {});
        otherFinding.projectId = "project-other";
        otherFinding.sessionId = "session-other";

        auto const projection = Project({ Session(), otherSession },
                                        { Finding("f-mine", "hermes", "This project's claim.", {}), otherFinding });
        Expect(projection.groups.size() == 1, "only this project's session is projected");
        Expect(projection.groups[0].sessionId == "session-1", "the group is this project's session");
        Expect(projection.orphanedFindingIds.empty(), "another project's finding is excluded, not orphaned");
        for (auto const& group : projection.groups)
            for (auto const& claim : group.claims)
                Expect(claim.claimEn != "Another project's claim.", "no cross-project claim leaks in");
    }

    // ------------------------------------------------------------------
    // 6. A missing participant is stated, never filled in.
    // ------------------------------------------------------------------
    void MissingParticipantStated()
    {
        auto const projection = Project({ Session({ "hermes" }, "RUNNING") },
                                        { Finding("f-hermes", "hermes", "Only one CLI spoke.", {}) });
        if (projection.groups.empty()) { Expect(false, "a question group is present"); return; }
        auto const& group = projection.groups[0];
        Expect(group.missingParticipants.size() == 2, "two required participants are missing");
        Expect(std::find(group.missingParticipants.begin(), group.missingParticipants.end(), "kilo-code") !=
                   group.missingParticipants.end(),
               "kilo-code is named missing");
        Expect(std::find(group.missingParticipants.begin(), group.missingParticipants.end(), "claude-code") !=
                   group.missingParticipants.end(),
               "claude-code is named missing");
        Expect(group.uncertaintyEn.find("did not participate") != std::string::npos,
               "uncertainty states the missing participation");
        Expect(!projection.complete, "a projection with missing participants is not complete");
    }

    // ------------------------------------------------------------------
    // 7. A finding is never inferred from a missing session record.
    // ------------------------------------------------------------------
    void OrphanFindingNotInferred()
    {
        auto orphan = Finding("f-orphan", "hermes", "A finding with no session.", {});
        orphan.sessionId = "session-absent";
        auto const projection = Project({ Session() }, { Finding("f-real", "kilo-code", "A recorded claim.", {}), orphan });
        Expect(projection.groups.size() == 1, "only the recorded session is projected");
        Expect(projection.orphanedFindingIds.size() == 1, "the orphaned finding is listed");
        Expect(projection.orphanedFindingIds[0] == "f-orphan", "the orphaned finding is named");
        for (auto const& group : projection.groups)
            for (auto const& claim : group.claims)
                Expect(claim.claimEn != "A finding with no session.",
                       "the orphaned finding is not inferred into a group");
    }

    // ------------------------------------------------------------------
    // 8. Output is bounded.
    // ------------------------------------------------------------------
    void BoundedOutput()
    {
        ResearchFindingStorageRecord finding = Finding("f-many", "hermes", std::string(5000, 'x'), {});
        for (int i = 0; i < 100; ++i)
        {
            ResearchSourceCitation citation;
            citation.title = "Source " + std::to_string(i);
            citation.origin = "repository";
            citation.sha256 = std::string(64, '0');
            citation.sha256[63] = static_cast<char>('a' + (i % 6));
            citation.sha256[62] = static_cast<char>('a' + ((i / 6) % 6));
            citation.sha256[61] = static_cast<char>('a' + ((i / 36) % 6));
            citation.verified = true;
            citation.accessedAtUtc = "2026-12-10T08:05:00.000Z";
            finding.sources.push_back(std::move(citation));
        }
        auto const projection = Project({ Session() }, { finding });
        if (projection.groups.empty() || projection.groups[0].claims.empty()) { Expect(false, "claim group is present"); return; }
        auto const& group = projection.groups[0];
        Expect(group.claims.size() == 1, "one claim is projected");
        Expect(group.claims[0].claimEn.size() <= mayasaba::ui::kMaxResearchViewerTextBytes,
               "claim text is bounded");
        Expect(group.claims[0].sources.size() <= mayasaba::ui::kMaxResearchViewerSourcesPerClaim,
               "sources per claim are bounded");
        Expect(group.truncated, "truncation is reported rather than silent");
        Expect(group.uncertaintyEn.size() <= mayasaba::ui::kMaxResearchViewerUncertaintyBytes,
               "uncertainty text is bounded");
    }

    // ------------------------------------------------------------------
    // 9. The projection is deterministic under reordered input.
    // ------------------------------------------------------------------
    void Determinism()
    {
        std::vector<ResearchSessionStorageRecord> sessions{
            Session({ "hermes", "kilo-code", "claude-code" }, "PARTIAL"),
        };
        auto second = Session();
        second.sessionId = "session-2";
        second.questionId = "question-0";
        sessions.push_back(second);

        std::vector<ResearchFindingStorageRecord> findings{
            Finding("f-2", "kilo-code", "A shared claim.", { Source("repository", Sha('f'), "docs/a.md") }),
            Finding("f-1", "hermes", "A shared claim.", { Source("repository", Sha('f'), "docs/a.md") }),
            Finding("f-3", "claude-code", "A different claim.",
                    { Source("web", Sha('1'), "https://example.test/b"), Source("web", Sha('2'), "https://example.test/c") }),
        };

        auto const first = Project(sessions, findings);
        std::reverse(sessions.begin(), sessions.end());
        std::reverse(findings.begin(), findings.end());
        for (auto& finding : findings) std::reverse(finding.sources.begin(), finding.sources.end());
        auto const secondRun = Project(sessions, findings);

        Expect(Serialize(first) == Serialize(secondRun),
               "reordered input produces an identical projection");
    }

    // ------------------------------------------------------------------
    // 10. Storage round-trip: sessions, findings and source citations persist.
    // ------------------------------------------------------------------
    void StorageRoundTrip()
    {
        auto const folder = std::filesystem::temp_directory_path() / "mayasaba-research-roundtrip";
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
        std::filesystem::create_directories(folder);
        {
            mayasaba::Storage store(folder / "research.db");
            store.BindProject(kProject, "Research", "C:/Projects/Research");

            store.SaveResearchSession(Session());
            auto finding = Finding("f-roundtrip", "claude-code", "The policy is recorded.",
                                   { Source("repository", Sha('9'), "docs/policy.md", true, 4, 8),
                                     Source("web", Sha('8'), "https://example.test/policy", false) },
                                   "UNVERIFIED", "f-other");
            store.SaveResearchFinding(finding);

            auto const session = store.GetResearchSession(kProject, "session-1");
            Expect(session.has_value(), "the session is read back");
            Expect(session->questionId == "question-1", "the question identity round-trips");
            Expect(session->approvedEpoch == 4, "the approved epoch round-trips");
            Expect(session->participatingClis.size() == 3, "the participating CLI set round-trips");

            auto const stored = store.GetResearchFinding(kProject, "f-roundtrip");
            Expect(stored.has_value(), "the finding is read back");
            Expect(stored->sources.size() == 2, "both source citations round-trip");
            Expect(stored->sources[0].startLine == 4 && stored->sources[0].endLine == 8,
                   "the line range round-trips");
            Expect(stored->sources[0].verified, "a verified citation stays verified");
            Expect(!stored->sources[1].verified, "an unverified citation stays unverified");
            Expect(stored->contradictionFindingId == "f-other", "the contradiction link round-trips");

            auto const loaded = store.LoadResearchFindings(kProject, "session-1");
            Expect(loaded.size() == 1, "the session-scoped query returns the finding");
            Expect(loaded[0].sources.size() == 2, "the batched source load returns both citations");

            // A second save is idempotent for the mutable state.
            auto updated = Session();
            updated.state = "PARTIAL";
            store.SaveResearchSession(updated);
            auto const reread = store.GetResearchSession(kProject, "session-1");
            Expect(reread.has_value() && reread->state == "PARTIAL",
                   "the session state is updated in place");
        }
        std::filesystem::remove_all(folder, ec);
    }

    // ------------------------------------------------------------------
    // 11. Storage isolation and immutable identity.
    // ------------------------------------------------------------------
    void StorageIsolationAndConflicts()
    {
        auto const folder = std::filesystem::temp_directory_path() / "mayasaba-research-isolation";
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
        std::filesystem::create_directories(folder);
        {
            mayasaba::Storage store(folder / "research.db");
            store.BindProject(kProject, "Research", "C:/Projects/Research");
            store.BindProject("project-other", "Other", "C:/Projects/Other");
            store.SaveResearchSession(Session());
            store.SaveResearchFinding(Finding("f-scoped", "hermes", "Scoped claim.",
                                              { Source("repository", Sha('7'), "docs/scoped.md") }));

            Expect(!store.GetResearchFinding("project-other", "f-scoped").has_value(),
                   "a finding is not readable through another project");
            Expect(store.LoadResearchFindings("project-other").empty(),
                   "another project's query returns no finding");
            Expect(!store.GetResearchSession("project-other", "session-1").has_value(),
                   "a session is not readable through another project");

            bool refused = false;
            try
            {
                store.SaveResearchFinding(Finding("f-scoped", "hermes", "A different claim.", {}));
            }
            catch (std::runtime_error const&) { refused = true; }
            Expect(refused, "a conflicting re-save of the same finding identity is refused");
            auto const unchanged = store.GetResearchFinding(kProject, "f-scoped");
            Expect(unchanged.has_value() && unchanged->claimEn == "Scoped claim.",
                   "the refused write left the recorded claim untouched");

            bool badHashRefused = false;
            try
            {
                auto bad = Finding("f-bad-hash", "hermes", "Bad hash.", { Source("web", "not-a-sha", "u") });
                store.SaveResearchFinding(bad);
            }
            catch (std::runtime_error const&) { badHashRefused = true; }
            Expect(badHashRefused, "a malformed source hash is refused");
            Expect(!store.GetResearchFinding(kProject, "f-bad-hash").has_value(),
                   "the refused finding was not recorded");

            bool tooManyRefused = false;
            try
            {
                auto tooMany = Finding("f-too-many", "hermes", "Too many sources.", {});
                for (int i = 0; i < 65; ++i)
                    tooMany.sources.push_back(Source("repository", Sha('6'), "docs/x.md"));
                store.SaveResearchFinding(tooMany);
            }
            catch (std::runtime_error const&) { tooManyRefused = true; }
            Expect(tooManyRefused, "an over-bound source list is refused");
        }
        std::filesystem::remove_all(folder, ec);
    }

    // ------------------------------------------------------------------
    // 12. Totals count distinct identities, not list entries.
    // ------------------------------------------------------------------
    void TotalsCountDistinctIdentities()
    {
        // Two claims. The first is asserted by hermes and kilo-code from the
        // SAME source identity; the second by claude-code from a different one.
        // Inputs: 3 findings, 2 source identities (one cited twice), 2 distinct
        // verifying citations, no contradiction, no silent participant.
        std::vector<ResearchFindingStorageRecord> findings{
            Finding("f-hermes", "hermes", "The shared claim.", { Source("repository", Sha('d'), "docs/policy.md") }),
            Finding("f-kilo", "kilo-code", "The shared claim.", { Source("repository", Sha('d'), "docs/policy.md") }),
            Finding("f-claude", "claude-code", "A separate claim.", { Source("web", Sha('e'), "https://example.test/x") }),
        };
        auto const projection = Project({ Session() }, findings);
        Expect(projection.groups.size() == 1, "one question group is projected");
        if (projection.groups.size() != 1) return;
        Expect(projection.groups[0].claims.size() == 2, "two claims are projected");
        Expect(projection.totals.findings == 3, "three distinct finding ids are counted");
        Expect(projection.totals.sources == 2,
               "a source identity cited by two claims counts once");
        Expect(projection.totals.sharedSources == 1,
               "the one identity cited by two CLIs is the only shared source");
        Expect(projection.totals.verifiedSources == 2,
               "each distinct verified identity is counted once");
        Expect(projection.totals.contradictions == 0, "no contradiction was recorded");
        Expect(projection.totals.silentClis == 0, "every participating CLI recorded a finding");
    }

    // ------------------------------------------------------------------
    // 13. A verified citation increments verifiedSources once per identity.
    // ------------------------------------------------------------------
    void VerifiedSourceCountsOncePerIdentity()
    {
        // Two claims (different text, so they stay separate) cite the SAME
        // identity, both verified. A third claim cites a different unverified
        // identity. Expected verifiedSources is 1, not 2 or 3.
        std::vector<ResearchFindingStorageRecord> findings{
            Finding("f-one", "hermes", "Claim one.", { Source("repository", Sha('7'), "docs/a.md", true) }),
            Finding("f-two", "kilo-code", "Claim two.", { Source("repository", Sha('7'), "docs/a.md", true) }),
            Finding("f-three", "claude-code", "Claim three.",
                    { Source("web", Sha('8'), "https://example.test/b", false) }),
        };
        auto const projection = Project({ Session() }, findings);
        Expect(projection.totals.sources == 2, "two distinct source identities are recorded");
        Expect(projection.totals.verifiedSources == 1,
               "a verified identity cited by two claims counts as one verified source");
        // repeatedAcrossClis is decided per claim: each claim here has one CLI
        // citing the identity, so no source entry is marked repeated even
        // though the identity recurs across claims.
        Expect(projection.totals.sharedSources == 0,
               "an identity cited by one CLI in each of two claims is not a shared source");
        Expect(projection.totals.findings == 3, "three distinct finding ids are counted");
    }

    // ------------------------------------------------------------------
    // 14. Every contradiction counts, resolved or not, with its producers.
    // ------------------------------------------------------------------
    void ContradictionTotalsAndProducers()
    {
        // f-a (hermes) links f-b (kilo-code); f-b links f-c, which is absent.
        // Expected: 2 contradiction records, 1 resolved and 1 unresolved.
        std::vector<ResearchFindingStorageRecord> findings{
            Finding("f-a", "hermes", "Retention is 30 days.", {}, "VERIFIED", "f-b"),
            Finding("f-b", "kilo-code", "Retention is 365 days.", {}, "CONTRADICTED", "f-c"),
        };
        auto const projection = Project({ Session() }, findings);
        if (projection.groups.empty()) { Expect(false, "a question group is present"); return; }
        auto const& group = projection.groups[0];
        Expect(group.contradictions.size() == 2, "both contradiction records are preserved");
        Expect(projection.totals.contradictions == 2,
               "an unresolved contradiction still counts in the total");

        int resolvedCount = 0;
        for (auto const& contradiction : group.contradictions)
        {
            if (contradiction.resolved) ++resolvedCount;
            if (contradiction.leftFindingId == "f-a" && contradiction.rightFindingId == "f-b")
            {
                Expect(contradiction.leftProducingClis == std::vector<std::string>{ "hermes" },
                       "the left side names its producing CLI");
                Expect(contradiction.rightProducingClis == std::vector<std::string>{ "kilo-code" },
                       "the right side names its producing CLI");
            }
            else if (contradiction.leftFindingId == "f-b" && contradiction.rightFindingId == "f-c")
            {
                Expect(contradiction.leftProducingClis == std::vector<std::string>{ "kilo-code" },
                       "a present side still names its producing CLI");
                Expect(contradiction.rightProducingClis.empty(),
                       "an absent linked finding has no guessed producer");
            }
            else
            {
                Expect(false, "an unexpected contradiction pair is recorded");
            }
        }
        Expect(resolvedCount == 1, "exactly one pair is resolved");
    }

    // ------------------------------------------------------------------
    // 15. Silent participants sum across question groups.
    // ------------------------------------------------------------------
    void SilentParticipantsSumAcrossGroups()
    {
        auto second = Session({ "hermes", "claude-code" });
        second.sessionId = "session-2";
        second.questionId = "question-2";

        auto firstFinding = Finding("f-s1", "hermes", "First group claim.", {});
        auto secondFinding = Finding("f-s2", "hermes", "Second group claim.", {});
        secondFinding.sessionId = "session-2";

        auto const projection = Project({ Session({ "hermes", "kilo-code" }), second },
                                        { firstFinding, secondFinding });
        Expect(projection.groups.size() == 2, "both question groups are projected");
        Expect(projection.totals.silentClis == 2,
               "one silent participant in each of two groups sums to two");
        Expect(projection.totals.findings == 2, "two distinct finding ids are counted");
    }

    // ------------------------------------------------------------------
    // 16. A finding id repeated across claims counts once.
    // ------------------------------------------------------------------
    void FindingIdRepeatedAcrossClaimsCountsOnce()
    {
        // The same finding identity appears with two different claim texts, so
        // it lands in two claims; the total must still count it once.
        std::vector<ResearchFindingStorageRecord> findings{
            Finding("f-dup", "hermes", "One wording.", { Source("repository", Sha('1'), "docs/one.md") }),
            Finding("f-dup", "hermes", "Another wording.", { Source("web", Sha('2'), "https://example.test/two") }),
        };
        auto const projection = Project({ Session({ "hermes" }) }, findings);
        Expect(projection.groups.size() == 1, "one question group is projected");
        if (projection.groups.empty()) return;
        Expect(projection.groups[0].claims.size() == 2, "the two wordings are two claims");
        Expect(projection.totals.findings == 1, "a finding id repeated across claims counts once");
        Expect(projection.totals.sources == 2, "the two distinct sources are both counted");
    }

    // ------------------------------------------------------------------
    // 17. A healthy projection carries no blocked reason, and an empty
    // project record still states that no session is recorded.
    // ------------------------------------------------------------------
    void HealthyProjectionHasNoBlockedReason()
    {
        std::vector<ResearchFindingStorageRecord> findings{
            Finding("f-hermes", "hermes", "The policy is recorded.",
                    { Source("repository", Sha('a'), "docs/policy.md", true) }),
            Finding("f-kilo", "kilo-code", "The policy is recorded.",
                    { Source("web", Sha('b'), "https://example.test/policy") }),
            Finding("f-claude", "claude-code", "The policy is recorded.",
                    { Source("document", Sha('c'), "C:/Docs/policy.pdf") }),
        };
        auto const projection = Project({ Session() }, findings);
        Expect(projection.groups.size() == 1, "one question group is projected");
        Expect(projection.complete, "a healthy complete session projects as complete");
        Expect(projection.blockedReasonEn.empty(),
               "a healthy projection does not announce that no research session exists");

        auto const empty = Project({}, {});
        Expect(empty.blockedReasonEn.find("No authorized research session") != std::string::npos,
               "an empty project record still states that no session is recorded");
    }

    // ------------------------------------------------------------------
    // 18. Truncated output can never be reported as complete.
    // ------------------------------------------------------------------
    void TruncatedOutputCannotBeComplete()
    {
        std::vector<ResearchSourceCitation> many;
        for (int i = 0; i < 65; ++i)
        {
            auto citation = Source("repository", Sha('a'), "docs/s" + std::to_string(i) + ".md");
            citation.sha256[63] = static_cast<char>('a' + (i % 26));
            citation.sha256[62] = static_cast<char>('0' + (i / 26));
            many.push_back(std::move(citation));
        }
        std::vector<ResearchFindingStorageRecord> findings{
            Finding("f-many", "hermes", "The source list is long.", many),
            Finding("f-kilo", "kilo-code", "The policy is recorded.",
                    { Source("web", Sha('b'), "https://example.test/policy") }),
            Finding("f-claude", "claude-code", "The policy is recorded.",
                    { Source("document", Sha('c'), "C:/Docs/policy.pdf") }),
        };
        auto const projection = Project({ Session() }, findings);
        if (projection.groups.empty()) { Expect(false, "a question group is present"); return; }
        Expect(projection.groups[0].truncated, "the cut source list marks the group truncated");
        Expect(!projection.complete, "a truncated group cannot make the projection complete");

        std::vector<ResearchSessionStorageRecord> sessions;
        for (int i = 0; i < 65; ++i)
        {
            auto session = Session();
            session.sessionId = "session-" + std::to_string(i);
            session.questionId = "question-" + std::to_string(i);
            sessions.push_back(session);
        }
        auto const manyGroups = Project(sessions, {});
        Expect(manyGroups.truncated, "the group list is truncated at the bounded maximum");
        Expect(!manyGroups.complete, "a projection truncated as a whole is not complete");
    }

    // ------------------------------------------------------------------
    // 19. Orphaned findings and contradictions respect the bounded maximum.
    // ------------------------------------------------------------------
    void OrphanAndContradictionListsAreBounded()
    {
        std::vector<ResearchFindingStorageRecord> orphans;
        for (int i = 0; i < 70; ++i)
        {
            auto orphan = Finding("f-orphan-" + std::to_string(i), "hermes", "Orphan claim.", {});
            orphan.sessionId = "session-absent";
            orphans.push_back(std::move(orphan));
        }
        auto const orphanProjection = Project({ Session() }, orphans);
        Expect(orphanProjection.orphanedFindingIds.size() == mayasaba::ui::kMaxResearchViewerListEntries,
               "the orphaned finding list is bounded");
        Expect(orphanProjection.truncated, "cutting the orphaned finding list reports truncation");

        std::vector<ResearchFindingStorageRecord> findings;
        for (int i = 0; i < 70; ++i)
            findings.push_back(Finding("f-" + std::to_string(i), "hermes",
                                       "Contradicting claim " + std::to_string(i), {}, "VERIFIED",
                                       "g-" + std::to_string(i)));
        auto const contradictionProjection = Project({ Session({ "hermes" }) }, findings);
        if (contradictionProjection.groups.empty()) { Expect(false, "a question group is present"); return; }
        Expect(contradictionProjection.groups[0].contradictions.size() ==
                   mayasaba::ui::kMaxResearchViewerListEntries,
               "the contradiction list is bounded");
        Expect(contradictionProjection.groups[0].truncated,
               "cutting the contradiction list reports truncation");
    }
}

int main()
{
    Run("1 three-CLI findings", &ThreeCliFindings);
    Run("2 repeated source is not independent", &RepeatedSourceIsNotIndependent);
    Run("3 contradictions preserved", &ContradictionsPreserved);
    Run("4 unverified citation stays unverified", &UnverifiedCitationStaysUnverified);
    Run("5 project isolation", &ProjectIsolation);
    Run("6 missing participant stated", &MissingParticipantStated);
    Run("7 orphan finding not inferred", &OrphanFindingNotInferred);
    Run("8 bounded output", &BoundedOutput);
    Run("9 determinism", &Determinism);
    Run("10 storage round-trip", &StorageRoundTrip);
    Run("11 storage isolation and conflicts", &StorageIsolationAndConflicts);
    Run("12 totals count distinct identities", &TotalsCountDistinctIdentities);
    Run("13 verified source counts once per identity", &VerifiedSourceCountsOncePerIdentity);
    Run("14 contradiction totals and producers", &ContradictionTotalsAndProducers);
    Run("15 silent participants sum across groups", &SilentParticipantsSumAcrossGroups);
    Run("16 finding id repeated across claims counts once", &FindingIdRepeatedAcrossClaimsCountsOnce);
    Run("17 healthy projection has no blocked reason", &HealthyProjectionHasNoBlockedReason);
    Run("18 truncated output cannot be complete", &TruncatedOutputCannotBeComplete);
    Run("19 orphan and contradiction lists are bounded", &OrphanAndContradictionListsAreBounded);

    std::cout << (g_failures == 0 ? "PASS" : "FAIL") << ": " << g_cases << " groups executed, "
              << g_checks << " checks, " << g_failures << " failure(s)\n";
    return g_failures == 0 ? 0 : 1;
}
