#include "CouncilEngine.h"
#include "PlanSyncService.h"
#include "RequirementDecisionService.h"
#include "Storage.h"
#include "WorkflowCoordinator.h"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#define EXPECT(cond) \
    do { \
        if (!(cond)) { \
            throw std::runtime_error(std::string("Assertion failed: ") + #cond + \
                " at " + __FILE__ + ":" + std::to_string(__LINE__)); \
        } \
    } while (0)

#define EXPECT_OP(op) \
    do { \
        auto const& _res = (op); \
        if (!_res.ok) { \
            throw std::runtime_error(std::string("Operation failed: ") + #op + \
                " [code=" + _res.errorCode + " msg=" + _res.messageEn + "]" + \
                " at " + __FILE__ + ":" + std::to_string(__LINE__)); \
        } \
    } while (0)

namespace
{
    using namespace mayasaba;
    using namespace mayasaba::council;
    using namespace mayasaba::decisions;
    using namespace mayasaba::plansync;
    using namespace mayasaba::gateway;

    int gPassed = 0;
    std::vector<std::string> gFailures;

    void Run(char const* id, char const* name, void (*fn)())
    {
        std::cout << "  [" << id << "] " << name << " ... " << std::flush;
        try
        {
            fn();
            std::cout << "PASS\n";
            ++gPassed;
        }
        catch (std::exception const& ex)
        {
            std::cout << "FAIL: " << ex.what() << "\n";
            gFailures.push_back(std::string(id) + ": " + ex.what());
        }
        catch (...)
        {
            std::cout << "FAIL: unknown exception\n";
            gFailures.push_back(std::string(id) + ": unknown exception");
        }
    }

    std::filesystem::path MakeTempTestDir(char const* tag)
    {
        auto dir = std::filesystem::temp_directory_path() /
            (std::string("mayasaba-council-") + tag + "-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(dir);
        return dir;
    }

    struct TempDirCleanup
    {
        std::filesystem::path dir;
        ~TempDirCleanup()
        {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    };

    // ------------------------------------------------------------------
    // Test 1: Role rotation formula i = (d + r - 1) mod 3 & 6 directed critiques
    // ------------------------------------------------------------------
    void TestCouncilRoleRotationAndCritiqueAssignments()
    {
        // Check pure role formula over (d, r)
        // d=1, r=1 -> (1 + 1 - 1) % 3 = 1 (KiloCode)
        auto r11 = CouncilEngine::ComputeRoles(1, 1);
        EXPECT(r11.chairProposer == Cli::KiloCode);

        // d=1, r=2 -> (1 + 2 - 1) % 3 = 2 (ClaudeCode)
        auto r12 = CouncilEngine::ComputeRoles(1, 2);
        EXPECT(r12.chairProposer == Cli::ClaudeCode);

        // d=2, r=1 -> (2 + 1 - 1) % 3 = 2 (ClaudeCode)
        auto r21 = CouncilEngine::ComputeRoles(2, 1);
        EXPECT(r21.chairProposer == Cli::ClaudeCode);

        // d=3, r=1 -> (3 + 1 - 1) % 3 = 0 (Hermes)
        auto r31 = CouncilEngine::ComputeRoles(3, 1);
        EXPECT(r31.chairProposer == Cli::Hermes);

        auto tmp = MakeTempTestDir("m3-1");
        TempDirCleanup cleanup{ tmp };
        Storage storage(tmp / "council.db");
        SqliteCouncilRepository repo(storage);
        CouncilEngine engine(repo);

        std::string const projId = "proj-council-1";
        std::string const ctxDig = std::string(64, '0');

        CreateDecisionPointRequest req;
        req.projectId = projId;
        req.triggerClass = TriggerClass::LifecycleGate;
        req.normalizedSubject = "Data ingestion architecture selection";
        req.questionEn = "Which data ingestion pipeline format shall be approved for project files?";
        req.approvedEpoch = 1;
        req.contextDigest = ctxDig;
        req.baselineContractDigest = std::string(64, 'a');

        auto ptRes = engine.CreateCouncilPoint(req);
        EXPECT(ptRes.ok);
        EXPECT(ptRes.point.has_value());
        EXPECT(ptRes.initialRound.has_value());
        EXPECT(ptRes.initialRound->roles.chairProposer == Cli::Hermes); // d=0, r=1 -> 0 (Hermes)

        std::string const roundId = ptRes.initialRound->roundId;

        // Must fail to collect proposals before baselines
        CouncilProposalInput p1;
        p1.cli = Cli::Hermes;
        p1.sessionId = "sess-h";
        p1.approvedEpoch = 1;
        p1.contextDigest = ctxDig;
        p1.optionTitleEn = "Hermes streaming JSON";
        p1.rationaleEn = "Hermes proposes streaming JSON format for robust parsing.";
        p1.expectedCostEn = "Low memory overhead.";
        p1.risksEn = "Slightly higher CPU usage during parsing.";
        p1.reversibilityEn = "High reversibility via configuration change.";
        ClaimInput c1;
        c1.claimId = "CLAIM-H1";
        c1.statementEn = "JSON streaming reduces memory usage during data processing.";
        p1.claims.push_back(c1);

        auto submitBeforeBaselines = engine.SubmitProposal(roundId, p1);
        EXPECT(!submitBeforeBaselines.ok);

        // Supply verified baselines for all 3 CLIs
        std::array<SessionBaselineProof, kCliCount> baselines;
        baselines[0] = { Cli::Hermes, "sess-h", 1, ctxDig, true };
        baselines[1] = { Cli::KiloCode, "sess-k", 1, ctxDig, true };
        baselines[2] = { Cli::ClaudeCode, "sess-c", 1, ctxDig, true };

        auto beginRes = engine.BeginProposalCollection(roundId, baselines);
        EXPECT(beginRes.ok);

        // Submit proposals for all 3
        EXPECT_OP(engine.SubmitProposal(roundId, p1));

        CouncilProposalInput p2;
        p2.cli = Cli::KiloCode;
        p2.sessionId = "sess-k";
        p2.approvedEpoch = 1;
        p2.contextDigest = ctxDig;
        p2.optionTitleEn = "Kilo binary records";
        p2.rationaleEn = "Kilo Code proposes flat binary records for high speed.";
        p2.expectedCostEn = "Zero parse overhead.";
        p2.risksEn = "Schema changes require version tags.";
        p2.reversibilityEn = "Moderate reversibility.";
        ClaimInput c2;
        c2.claimId = "CLAIM-K1";
        c2.statementEn = "Flat binary records avoid extra parse delay.";
        p2.claims.push_back(c2);
        EXPECT_OP(engine.SubmitProposal(roundId, p2));

        CouncilProposalInput p3;
        p3.cli = Cli::ClaudeCode;
        p3.sessionId = "sess-c";
        p3.approvedEpoch = 1;
        p3.contextDigest = ctxDig;
        p3.optionTitleEn = "Claude canonical JSON";
        p3.rationaleEn = "Claude Code proposes canonical JSON format for secure hashing.";
        p3.expectedCostEn = "Minimal CPU cost.";
        p3.risksEn = "Strict sorting requirement on keys.";
        p3.reversibilityEn = "High reversibility.";
        ClaimInput c3;
        c3.claimId = "CLAIM-C1";
        c3.statementEn = "Canonical JSON produces standard records across all three agent platforms.";
        p3.claims.push_back(c3);
        EXPECT_OP(engine.SubmitProposal(roundId, p3));

        // Before freezing, disclosed proposals must be empty
        EXPECT(engine.GetDisclosedProposals(roundId).empty());

        // Freeze proposals and assign directed critiques
        auto freezeRes = engine.FreezeProposalsAndAssignCritiques(roundId);
        EXPECT(freezeRes.ok);

        // Now disclosed proposals are visible
        auto disclosed = engine.GetDisclosedProposals(roundId);
        EXPECT(disclosed.size() == 3);

        // Verify exactly 6 directed critique assignments exist (no self-critiques)
        auto roundOpt = repo.GetRound(roundId);
        EXPECT(roundOpt.has_value());
        EXPECT(roundOpt->critiqueAssignments.size() == 6);

        for (auto const& ac : roundOpt->critiqueAssignments)
        {
            EXPECT(ac.reviewerCli != ac.targetCli); // Zero self-critiques
        }

        // Self-critique submission must be refused
        CritiqueInput selfCrit;
        selfCrit.reviewerCli = Cli::Hermes;
        selfCrit.targetCli = Cli::Hermes;
        selfCrit.summaryEn = "Self critique should never be permitted.";
        selfCrit.failureConditionEn = "Identical reviewer and target CLI.";
        selfCrit.falsifiableCheckEn = "Compiler assertion on reviewer != target.";
        auto selfRes = engine.SubmitDirectedCritique(roundId, selfCrit);
        EXPECT(!selfRes.ok);
    }

    // ------------------------------------------------------------------
    // Test 2: Full council lifecycle to consensus & CandidateDecisionOutcome
    // ------------------------------------------------------------------
    void TestFullCouncilLifecycleToConsensus()
    {
        auto tmp = MakeTempTestDir("m3-2");
        TempDirCleanup cleanup{ tmp };
        Storage storage(tmp / "council.db");
        SqliteCouncilRepository repo(storage);
        CouncilEngine engine(repo);

        std::string const projId = "proj-council-2";
        std::string const ctxDig = std::string(64, '0');

        EvidenceRecord ev;
        ev.evidenceId = "E-SQLITE-1";
        ev.state = EvidenceState::Supported;
        ev.observationIdentity = "obs-winsqlite3-wal";
        std::vector<EvidenceRecord> evStore = { ev };

        CreateDecisionPointRequest req;
        req.projectId = projId;
        req.triggerClass = TriggerClass::LifecycleGate;
        req.normalizedSubject = "SQLite vs Flat File";
        req.questionEn = "Shall SQLite with WAL mode be adopted for controller storage?";
        req.approvedEpoch = 1;
        req.contextDigest = ctxDig;
        req.baselineContractDigest = std::string(64, 'b');

        auto ptRes = engine.CreateCouncilPoint(req);
        EXPECT(ptRes.ok);
        std::string const roundId = ptRes.initialRound->roundId;

        std::array<SessionBaselineProof, kCliCount> baselines;
        baselines[0] = { Cli::Hermes, "sess-h", 1, ctxDig, true };
        baselines[1] = { Cli::KiloCode, "sess-k", 1, ctxDig, true };
        baselines[2] = { Cli::ClaudeCode, "sess-c", 1, ctxDig, true };
        EXPECT(engine.BeginProposalCollection(roundId, baselines).ok);

        CouncilProposalInput p1;
        p1.cli = Cli::Hermes;
        p1.sessionId = "sess-h";
        p1.approvedEpoch = 1;
        p1.contextDigest = ctxDig;
        p1.optionTitleEn = "Hermes SQLite proposal";
        p1.rationaleEn = "Hermes strongly recommends SQLite for local controller state.";
        p1.expectedCostEn = "Zero infrastructure cost.";
        p1.risksEn = "Single writer queue needed.";
        p1.reversibilityEn = "High reversibility.";
        ClaimInput cl1;
        cl1.claimId = "C-H";
        cl1.statementEn = "SQLite provides atomic transaction guarantees.";
        cl1.classification = ClaimClassification::EmpiricalObservation;
        cl1.loadBearing = true;
        cl1.sourceIds = { "E-SQLITE-1" };
        cl1.evidenceState = EvidenceState::Supported;
        p1.claims.push_back(cl1);

        CouncilProposalInput p2;
        p2.cli = Cli::KiloCode;
        p2.sessionId = "sess-k";
        p2.approvedEpoch = 1;
        p2.contextDigest = ctxDig;
        p2.optionTitleEn = "Kilo SQLite proposal";
        p2.rationaleEn = "Kilo Code supports SQLite WAL mode for multiple operations.";
        p2.expectedCostEn = "Fast WAL checkpointing.";
        p2.risksEn = "File handle sharing across processes.";
        p2.reversibilityEn = "High reversibility.";
        ClaimInput cl2;
        cl2.claimId = "C-K";
        cl2.statementEn = "SQLite WAL mode allows multiple readers.";
        cl2.loadBearing = false;
        p2.claims.push_back(cl2);

        CouncilProposalInput p3;
        p3.cli = Cli::ClaudeCode;
        p3.sessionId = "sess-c";
        p3.approvedEpoch = 1;
        p3.contextDigest = ctxDig;
        p3.optionTitleEn = "Claude SQLite proposal";
        p3.rationaleEn = "Claude Code agrees SQLite is native on Windows 11.";
        p3.expectedCostEn = "Native OS library.";
        p3.risksEn = "Windows update schema migrations.";
        p3.reversibilityEn = "High reversibility.";
        ClaimInput cl3;
        cl3.claimId = "C-C";
        cl3.statementEn = "SQLite is fully native on Windows 11.";
        cl3.loadBearing = false;
        p3.claims.push_back(cl3);

        EXPECT_OP(engine.SubmitProposal(roundId, p1));
        EXPECT_OP(engine.SubmitProposal(roundId, p2));
        EXPECT_OP(engine.SubmitProposal(roundId, p3));
        EXPECT(engine.FreezeProposalsAndAssignCritiques(roundId).ok);

        auto roundOpt = repo.GetRound(roundId);
        EXPECT(roundOpt.has_value());
        std::string posH, posK, posC;
        for (auto const& p : roundOpt->proposals)
        {
            if (p.cli == Cli::Hermes) posH = p.positionId;
            else if (p.cli == Cli::KiloCode) posK = p.positionId;
            else if (p.cli == Cli::ClaudeCode) posC = p.positionId;
        }
        EXPECT(!posH.empty() && !posK.empty() && !posC.empty());

        // Submit all 6 directed critiques
        auto makeCrit = [&](Cli rev, Cli tgt, std::string const& posId) -> CritiqueInput
        {
            CritiqueInput ci;
            ci.reviewerCli = rev;
            ci.targetCli = tgt;
            ci.targetPositionId = posId;
            ci.approvedEpoch = 1;
            ci.contextDigest = ctxDig;
            ci.summaryEn = "Directed critique reviewing storage proposal design.";
            ci.failureConditionEn = "Failure would manifest if disk write fails.";
            ci.falsifiableCheckEn = "Verified by SQLite rollback journal or WAL recovery.";
            if (tgt == Cli::Hermes) ci.targetClaimIds = { "C-H" };
            else if (tgt == Cli::KiloCode) ci.targetClaimIds = { "C-K" };
            else ci.targetClaimIds = { "C-C" };
            // C11 Q2: a REFUTED_BY_EVIDENCE row may only cite evidence the
            // critique itself is linked to, so the critique records its source.
            ci.evidenceIds = { "E-SQLITE-1" };
            return ci;
        };

        EXPECT_OP(engine.SubmitDirectedCritique(roundId, makeCrit(Cli::Hermes, Cli::KiloCode, posK)));
        EXPECT_OP(engine.SubmitDirectedCritique(roundId, makeCrit(Cli::Hermes, Cli::ClaudeCode, posC)));
        EXPECT_OP(engine.SubmitDirectedCritique(roundId, makeCrit(Cli::KiloCode, Cli::Hermes, posH)));
        EXPECT_OP(engine.SubmitDirectedCritique(roundId, makeCrit(Cli::KiloCode, Cli::ClaudeCode, posC)));
        EXPECT_OP(engine.SubmitDirectedCritique(roundId, makeCrit(Cli::ClaudeCode, Cli::Hermes, posH)));
        EXPECT_OP(engine.SubmitDirectedCritique(roundId, makeCrit(Cli::ClaudeCode, Cli::KiloCode, posK)));

        EXPECT(engine.CloseCritiques(roundId).ok);

        auto roundAfterCrit = repo.GetRound(roundId);
        EXPECT(roundAfterCrit.has_value());
        auto findCritIdFor = [&](Cli targetAuthor) -> std::string
        {
            for (auto const& c : roundAfterCrit->critiques)
            {
                if (c.targetCli == targetAuthor) return c.critiqueId;
            }
            return "";
        };

        // Submit rebuttals from all 3
        auto makeRebuttal = [&](Cli author, std::string const& posId) -> RebuttalInput
        {
            RebuttalInput rb;
            rb.authorCli = author;
            rb.targetCritiqueId = findCritIdFor(author);
            rb.targetPositionId = posId;
            rb.approvedEpoch = 1;
            rb.contextDigest = ctxDig;
            rb.rebuttalEn = "Reviewer acknowledges peer critique and confirms atomic persistence design.";
            return rb;
        };

        EXPECT_OP(engine.SubmitRebuttal(roundId, makeRebuttal(Cli::Hermes, posH)));
        EXPECT_OP(engine.SubmitRebuttal(roundId, makeRebuttal(Cli::KiloCode, posK)));
        EXPECT_OP(engine.SubmitRebuttal(roundId, makeRebuttal(Cli::ClaudeCode, posC)));

        EXPECT(engine.CloseRebuttals(roundId).ok);

        // Chair is Hermes (d=0, r=1)
        SynthesisInput syn;
        syn.chairCli = Cli::Hermes;
        syn.approvedEpoch = 1;
        syn.contextDigest = ctxDig;
        syn.survivingPositionIds = { posH, posK, posC };
        syn.summaryEn = "Consensus reached: Adopt SQLite with WAL mode for local controller persistence.";
        syn.rationaleEn = "All three CLIs agreed SQLite provides reliable and atomic persistence.";
        syn.proposedResolutionEn = "Implement Layer 13 storage with winsqlite3 and WAL mode.";

        // Populate 6-slot Claim-to-Critique Coverage Matrix
        auto roundCrit = repo.GetRound(roundId);
        EXPECT(roundCrit.has_value());

        for (auto const& cr : roundCrit->critiques)
        {
            DirectedCritiqueCoverage cov;
            cov.slot = cr.slot;
            cov.critiqueId = cr.critiqueId;
            cov.targetPositionId = cr.targetPositionId;
            cov.targetClaimIds = cr.targetClaimIds;
            cov.contextDigest = cr.contextDigest;
            cov.disposition = CritiqueDisposition::RefutedByEvidence;
            cov.evidenceIds = { "E-SQLITE-1" };
            cov.checksSummaryEn = "Critique resolved by verified independent SQLite test evidence.";
            syn.coverageMatrix.push_back(std::move(cov));
        }

        auto synRes = engine.SubmitSynthesis(roundId, syn, evStore);
        EXPECT_OP(synRes);

        auto roundAfterSyn = repo.GetRound(roundId);
        EXPECT(roundAfterSyn.has_value());
        EXPECT(roundAfterSyn->synthesis.has_value());
        std::string const synId = roundAfterSyn->synthesis->synthesisId;
        std::string const synDigest = roundAfterSyn->synthesis->synthesisDigest;
        std::string const covDigest = roundAfterSyn->synthesis->coverageDigest;
        EXPECT(!synDigest.empty() && !covDigest.empty());

        // Both non-chair members review the exact synthesis digest
        SynthesisReviewInput rev1;
        rev1.reviewerCli = Cli::KiloCode;
        rev1.synthesisId = synId;
        rev1.synthesisDigest = synDigest;
        rev1.coverageDigest = covDigest;
        rev1.approvedEpoch = 1;
        rev1.contextDigest = ctxDig;
        rev1.disposition = SynthesisReviewDisposition::Accept;
        rev1.notesEn = "Kilo Code agrees with SQLite synthesis.";

        SynthesisReviewInput rev2;
        rev2.reviewerCli = Cli::ClaudeCode;
        rev2.synthesisId = synId;
        rev2.synthesisDigest = synDigest;
        rev2.coverageDigest = covDigest;
        rev2.approvedEpoch = 1;
        rev2.contextDigest = ctxDig;
        rev2.disposition = SynthesisReviewDisposition::Accept;
        rev2.notesEn = "Claude Code agrees with SQLite synthesis.";

        EXPECT_OP(engine.SubmitSynthesisReview(roundId, rev1));
        EXPECT_OP(engine.SubmitSynthesisReview(roundId, rev2));

        // Seal round
        RoundSealEvaluationInput sealInput;
        sealInput.authorityValid = true;
        sealInput.evidenceStore = evStore;
        auto sealRes = engine.SealCouncilRound(roundId, sealInput);
        EXPECT(sealRes.ok);
        if (!sealRes.sealed)
        {
            throw std::runtime_error(std::string("Seal failed [code=") + sealRes.errorCode +
                " msg=" + sealRes.messageEn + " gate=" + QualityGateOutcomeText(sealRes.qualityGate) + "]");
        }
        EXPECT(sealRes.sealed);
        EXPECT(sealRes.sealed);
        EXPECT(sealRes.externalOutcome == ExternalRoundOutcome::Synthesized);
        EXPECT(sealRes.candidateOutcome.has_value());
        EXPECT(sealRes.candidateOutcome->allPositiveGatesPassed);
    }

    // ------------------------------------------------------------------
    // Test 11: Coverage dispositions prove the exact critique they name and a
    // blocking objection prevents a positive seal.
    // ------------------------------------------------------------------
    void TestCoverageIdentityAndBlockingObjection()
    {
        auto tmp = MakeTempTestDir("m3-11");
        TempDirCleanup cleanup{ tmp };
        Storage storage(tmp / "council.db");
        SqliteCouncilRepository repo(storage);
        CouncilEngine engine(repo);

        std::string const ctxDig = std::string(64, '0');

        EvidenceRecord linkedEv;
        linkedEv.evidenceId = "E-LINKED";
        linkedEv.state = EvidenceState::Supported;
        linkedEv.observationIdentity = "obs-linked";
        EvidenceRecord unlinkedEv;
        unlinkedEv.evidenceId = "E-UNLINKED";
        unlinkedEv.state = EvidenceState::Supported;
        unlinkedEv.observationIdentity = "obs-unlinked";
        std::vector<EvidenceRecord> evStore = { linkedEv, unlinkedEv };

        CreateDecisionPointRequest req;
        req.projectId = "proj-council-11";
        req.triggerClass = TriggerClass::LifecycleGate;
        req.normalizedSubject = "Coverage identity";
        req.questionEn = "Does the coverage matrix prove the exact critique it names?";
        req.approvedEpoch = 1;
        req.contextDigest = ctxDig;
        req.baselineContractDigest = std::string(64, 'd');

        auto ptRes = engine.CreateCouncilPoint(req);
        EXPECT(ptRes.ok);
        std::string const roundId = ptRes.initialRound->roundId;

        std::array<SessionBaselineProof, kCliCount> baselines;
        baselines[0] = { Cli::Hermes, "sess-h", 1, ctxDig, true };
        baselines[1] = { Cli::KiloCode, "sess-k", 1, ctxDig, true };
        baselines[2] = { Cli::ClaudeCode, "sess-c", 1, ctxDig, true };
        EXPECT(engine.BeginProposalCollection(roundId, baselines).ok);

        std::map<std::string, std::string> claimByPosition;
        for (int i = 0; i < kCliCount; ++i)
        {
            auto const cli = static_cast<Cli>(i);
            CouncilProposalInput p;
            p.cli = cli;
            p.sessionId = std::string("sess-") + CliKey(cli);
            p.approvedEpoch = 1;
            p.contextDigest = ctxDig;
            p.optionTitleEn = "Isolated staging option";
            p.rationaleEn = "Execute in isolated staging and validate before publication.";
            p.expectedCostEn = "One bounded attempt.";
            p.risksEn = "Low risk under directory isolation.";
            p.reversibilityEn = "Reversible through the publication journal.";
            ClaimInput cl;
            cl.claimId = std::string("CLAIM-") + CliKey(cli);
            cl.statementEn = "Valid English claim statement.";
            cl.loadBearing = false;
            p.claims.push_back(cl);
            auto const propRes = engine.SubmitProposal(roundId, p);
            if (!propRes.ok)
            {
                throw std::runtime_error("proposal refused [" + propRes.errorCode + "]: " + propRes.messageEn);
            }
            claimByPosition[propRes.round->proposals.back().positionId] = cl.claimId;
        }
        EXPECT(engine.FreezeProposalsAndAssignCritiques(roundId).ok);

        auto roundOpt = repo.GetRound(roundId);
        EXPECT(roundOpt.has_value());

        auto const assignments = roundOpt->critiqueAssignments;
        for (auto const& a : assignments)
        {
            CritiqueInput ci;
            ci.reviewerCli = a.reviewerCli;
            ci.targetCli = a.targetCli;
            ci.targetPositionId = a.targetPositionId;
            ci.targetClaimIds = { claimByPosition.at(a.targetPositionId) };
            ci.approvedEpoch = 1;
            ci.contextDigest = ctxDig;
            ci.summaryEn = "Directed critique reviewing storage proposal design.";
            ci.failureConditionEn = "Failure would manifest if disk write fails.";
            ci.falsifiableCheckEn = "Verified by SQLite rollback journal or WAL recovery.";
            ci.evidenceIds = { "E-LINKED" };
            ci.blocksPositiveResult = roundOpt->critiques.empty();
            auto const critRes = engine.SubmitDirectedCritique(roundId, ci);
            EXPECT(critRes.ok);
            roundOpt = critRes.round;
        }
        // The first submitted critique is the blocking objection.
        EXPECT(engine.CloseCritiques(roundId).ok);

        auto critRound = repo.GetRound(roundId);
        EXPECT(critRound.has_value());
        EXPECT(!critRound->critiques.empty());
        std::string const blockingCritiqueId = critRound->critiques.front().critiqueId;
        std::map<std::string, std::string> revisionForCritique;
        for (auto const& c : critRound->critiques)
        {
            RebuttalInput rb;
            rb.authorCli = c.targetCli;
            rb.targetCritiqueId = c.critiqueId;
            rb.targetPositionId = c.targetPositionId;
            rb.approvedEpoch = 1;
            rb.contextDigest = ctxDig;
            rb.rebuttalEn = "Reviewer acknowledges peer critique and confirms atomic persistence design.";
            rb.createRevision = true;
            rb.revisedRationaleEn = "All three CLIs agreed SQLite provides reliable and atomic persistence.";
            auto const rebRes = engine.SubmitRebuttal(roundId, rb);
            EXPECT(rebRes.ok);
            EXPECT(!rebRes.round->revisions.empty());
            revisionForCritique[c.critiqueId] = rebRes.round->revisions.back().revisionId;
        }
        EXPECT(engine.CloseRebuttals(roundId).ok);

        auto synRound = repo.GetRound(roundId);
        EXPECT(synRound.has_value());
        SynthesisInput syn;
        syn.chairCli = synRound->roles.chairProposer;
        syn.approvedEpoch = 1;
        syn.contextDigest = ctxDig;
        for (auto const& p : synRound->proposals) syn.survivingPositionIds.push_back(p.positionId);
        syn.summaryEn = "Consensus reached: Adopt SQLite with WAL mode for local controller persistence.";
        syn.rationaleEn = "All three CLIs agreed SQLite provides reliable and atomic persistence.";
        syn.proposedResolutionEn = "Implement Layer 13 storage with winsqlite3 and WAL mode.";

        auto buildCoverage = [&](std::string const& mode) {
            std::vector<DirectedCritiqueCoverage> rows;
            for (auto const& c : synRound->critiques)
            {
                DirectedCritiqueCoverage cov;
                cov.slot = c.slot;
                cov.critiqueId = c.critiqueId;
                cov.targetPositionId = c.targetPositionId;
                cov.targetClaimIds = c.targetClaimIds;
                cov.contextDigest = ctxDig;
                cov.checksSummaryEn = "Critique resolved by verified independent SQLite test evidence.";
                if (mode == "crossed")
                {
                    cov.disposition = CritiqueDisposition::ResolvedByRevision;
                    for (auto const& other : synRound->critiques)
                    {
                        if (other.critiqueId != c.critiqueId && other.targetPositionId == c.targetPositionId)
                        {
                            cov.successorRevisionId = revisionForCritique.at(other.critiqueId);
                            break;
                        }
                    }
                }
                else if (mode == "claims")
                {
                    cov.disposition = CritiqueDisposition::ResolvedByRevision;
                    cov.successorRevisionId = revisionForCritique.at(c.critiqueId);
                    cov.targetClaimIds.clear();
                }
                else if (mode == "unlinked")
                {
                    cov.disposition = CritiqueDisposition::RefutedByEvidence;
                    cov.evidenceIds = { "E-UNLINKED" };
                }
                else // linked
                {
                    cov.disposition = CritiqueDisposition::RefutedByEvidence;
                    cov.evidenceIds = { "E-LINKED" };
                }
                rows.push_back(std::move(cov));
            }
            return rows;
        };

        auto attempt = [&](std::string const& mode) {
            SynthesisInput s = syn;
            s.coverageMatrix = buildCoverage(mode);
            return engine.SubmitSynthesis(roundId, s, evStore);
        };

        // A revision of the same position whose rebuttal answers a DIFFERENT
        // critique must not resolve this one.
        EXPECT(!attempt("crossed").ok);
        // A row naming other claim IDs is not a row for this critique.
        EXPECT(!attempt("claims").ok);
        // Supported evidence the critique never cited cannot refute it.
        EXPECT(!attempt("unlinked").ok);
        // The exact linked chain is accepted.
        EXPECT(attempt("linked").ok);

        auto sealedRound = repo.GetRound(roundId);
        EXPECT(sealedRound.has_value() && sealedRound->synthesis.has_value());
        std::string const synId = sealedRound->synthesis->synthesisId;
        std::string const synDigest = sealedRound->synthesis->synthesisDigest;
        std::string const covDigest = sealedRound->synthesis->coverageDigest;
        for (int i = 0; i < kCliCount; ++i)
        {
            auto const cli = static_cast<Cli>(i);
            if (cli == sealedRound->roles.chairProposer) continue;
            SynthesisReviewInput rv;
            rv.reviewerCli = cli;
            rv.synthesisId = synId;
            rv.synthesisDigest = synDigest;
            rv.coverageDigest = covDigest;
            rv.approvedEpoch = 1;
            rv.contextDigest = ctxDig;
            rv.disposition = SynthesisReviewDisposition::Accept;
            rv.notesEn = "Kilo Code agrees with SQLite synthesis.";
            EXPECT(engine.SubmitSynthesisReview(roundId, rv).ok);
        }

        RoundSealEvaluationInput sealInput;
        sealInput.authorityValid = true;
        sealInput.evidenceStore = evStore;

        // Positive control: the blocking critique is genuinely resolved.
        auto const positive = engine.SealCouncilRound(roundId, sealInput);
        EXPECT(positive.sealed);
        EXPECT(positive.externalOutcome == ExternalRoundOutcome::Synthesized);
        EXPECT(positive.candidateOutcome.has_value());

        // Re-seal a round whose blocking critique now points at another
        // critique's revision: C02:61 forbids a positive result.
        auto mutated = *repo.GetRound(roundId);
        EXPECT(mutated.synthesis.has_value());
        for (auto& cov : mutated.synthesis->coverageMatrix)
        {
            if (cov.critiqueId != blockingCritiqueId) continue;
            cov.disposition = CritiqueDisposition::ResolvedByRevision;
            for (auto const& other : mutated.critiques)
            {
                if (other.critiqueId != blockingCritiqueId &&
                    other.targetPositionId == cov.targetPositionId)
                {
                    cov.successorRevisionId = revisionForCritique.at(other.critiqueId);
                    break;
                }
            }
            break;
        }
        std::string saveErr;
        EXPECT(repo.SaveRound(mutated, saveErr));

        auto const blocked = engine.SealCouncilRound(roundId, sealInput);
        EXPECT(!blocked.candidateOutcome.has_value());
        EXPECT(blocked.externalOutcome != ExternalRoundOutcome::Synthesized);
        EXPECT(blocked.externalOutcome != ExternalRoundOutcome::Converged);
    }

    // ------------------------------------------------------------------
    // Test 3: English-only prose enforcement & hollow/ACK critique refusal
    // ------------------------------------------------------------------
    void TestEnglishProseAndHollowRefusal()
    {
        EXPECT(CouncilEngine::ValidateCouncilEnglishProse("This is clean English prose."));
        EXPECT(!CouncilEngine::ValidateCouncilEnglishProse("Dies ist ein deutscher Text."));
        EXPECT(!CouncilEngine::ValidateCouncilEnglishProse("这是一段中文测试文本。"));

        auto tmp = MakeTempTestDir("m3-3");
        TempDirCleanup cleanup{ tmp };
        Storage storage(tmp / "council.db");
        SqliteCouncilRepository repo(storage);
        CouncilEngine engine(repo);

        std::string const ctxDig = std::string(64, '0');
        CreateDecisionPointRequest req;
        req.projectId = "proj-eng-1";
        req.triggerClass = TriggerClass::LifecycleGate;
        req.normalizedSubject = "Language gate check";
        req.questionEn = "Does non-English agent prose fail closed?";
        req.approvedEpoch = 1;
        req.contextDigest = ctxDig;
        req.baselineContractDigest = std::string(64, 'c');

        auto ptRes = engine.CreateCouncilPoint(req);
        EXPECT(ptRes.ok);
        std::string const roundId = ptRes.initialRound->roundId;

        std::array<SessionBaselineProof, kCliCount> baselines;
        baselines[0] = { Cli::Hermes, "s-h", 1, ctxDig, true };
        baselines[1] = { Cli::KiloCode, "s-k", 1, ctxDig, true };
        baselines[2] = { Cli::ClaudeCode, "s-c", 1, ctxDig, true };
        EXPECT(engine.BeginProposalCollection(roundId, baselines).ok);

        // Non-English proposal must be rejected fail-closed
        CouncilProposalInput nonEngProp;
        nonEngProp.cli = Cli::Hermes;
        nonEngProp.sessionId = "s-h";
        nonEngProp.approvedEpoch = 1;
        nonEngProp.contextDigest = ctxDig;
        nonEngProp.optionTitleEn = "Deutscher Vorschlag";
        nonEngProp.rationaleEn = "Dies ist ein ungültiger deutscher Vorschlag.";
        nonEngProp.expectedCostEn = "Keine";
        nonEngProp.risksEn = "Unbekannt";
        nonEngProp.reversibilityEn = "Hoch";

        auto propRes = engine.SubmitProposal(roundId, nonEngProp);
        EXPECT(!propRes.ok);

        // Submit valid English proposals
        auto makeProp = [&](Cli cli, std::string const& sess) -> CouncilProposalInput
        {
            CouncilProposalInput p;
            p.cli = cli;
            p.sessionId = sess;
            p.approvedEpoch = 1;
            p.contextDigest = ctxDig;
            p.optionTitleEn = "Valid English Option";
            p.rationaleEn = "Valid English position statement.";
            p.expectedCostEn = "Low cost.";
            p.risksEn = "Low risk.";
            p.reversibilityEn = "High reversibility.";
            ClaimInput c;
            c.claimId = "CLAIM-V";
            c.statementEn = "Valid English claim statement.";
            p.claims.push_back(c);
            return p;
        };

        EXPECT(engine.SubmitProposal(roundId, makeProp(Cli::Hermes, "s-h")).ok);
        EXPECT(engine.SubmitProposal(roundId, makeProp(Cli::KiloCode, "s-k")).ok);
        EXPECT(engine.SubmitProposal(roundId, makeProp(Cli::ClaudeCode, "s-c")).ok);
        EXPECT(engine.FreezeProposalsAndAssignCritiques(roundId).ok);

        auto roundOpt = repo.GetRound(roundId);
        EXPECT(roundOpt.has_value());
        std::string posK = roundOpt->proposals[1].positionId;

        // Hollow conversational critique ("LGTM", "I agree", ACK) must be rejected
        CritiqueInput hollow1;
        hollow1.reviewerCli = Cli::Hermes;
        hollow1.targetCli = Cli::KiloCode;
        hollow1.targetPositionId = posK;
        hollow1.approvedEpoch = 1;
        hollow1.contextDigest = ctxDig;
        hollow1.isAckOnly = true;
        hollow1.summaryEn = "Looks good to me.";
        hollow1.failureConditionEn = "None";
        hollow1.falsifiableCheckEn = "None";
        EXPECT(!engine.SubmitDirectedCritique(roundId, hollow1).ok);

        CritiqueInput hollow2 = hollow1;
        hollow2.isAckOnly = false;
        hollow2.summaryEn = "I agree with everything proposed.";
        EXPECT(!engine.SubmitDirectedCritique(roundId, hollow2).ok);
    }

    // ------------------------------------------------------------------
    // Test 4: Requirement & Binding Decision authority invariants
    // ------------------------------------------------------------------
    void TestRequirementDecisionAuthority()
    {
        auto tmp = MakeTempTestDir("m3-4");
        TempDirCleanup cleanup{ tmp };
        Storage storage(tmp / "council.db");
        SqliteRequirementDecisionRepository repo(storage);
        RequirementDecisionService service(repo);

        std::string const projId = "proj-dec-1";
        std::uint64_t const epoch = 1;
        std::string const ctxDigest = std::string(64, '1');

        // Propose requirement
        auto reqRes = service.ProposeRequirement(
            projId, epoch, ctxDigest, "contrib-1", "wr-1",
            "REQ-1", "Controller must log all transactions durably.", { "AC-1: Log entries exist on disk." }, "idemp-req-1");
        EXPECT(reqRes.ok);
        EXPECT(reqRes.value.has_value());
        std::string const reqId = reqRes.value->requirementId;
        EXPECT(reqRes.value->status == RequirementStatus::Proposed);

        // Execution gate must be blocked before approval
        auto gate1 = service.EvaluateExecutionGate(projId, epoch, { reqId }, {});
        EXPECT(!gate1.authorized);

        // Approve requirement
        UserApprovalProof approval;
        approval.approvalId = "app-1";
        approval.commandId = "cmd-app";
        approval.operationId = "op-1";
        approval.projectId = projId;
        approval.approvedEpoch = epoch;
        approval.targetRecordId = reqId;
        approval.targetDigest = reqRes.value->recordDigest;
        approval.contributionId = "contrib-1";
        approval.issuedAtUtc = UtcTimestampNow();

        PolicyCheckResult policyPermit;
        policyPermit.verdict = PolicyVerdict::Permitted;
        policyPermit.policyRuleId = "RULE-ALLOW-REQ";

        auto appRes = service.ApproveRequirement(projId, reqId, epoch, approval, policyPermit, "idemp-app-1");
        EXPECT(appRes.ok);
        EXPECT(appRes.value->status == RequirementStatus::Approved);

        // Candidate decision from Council
        CandidateDecisionOutcome candidate;
        candidate.projectId = projId;
        candidate.decisionPointId = "dp-test-1";
        candidate.roundId = "rnd-test-1";
        candidate.approvedEpoch = epoch;
        candidate.contextDigest = ctxDigest;
        candidate.externalOutcome = "SYNTHESIZED";
        candidate.evidenceIds = { "EVID-1" };
        candidate.allPositiveGatesPassed = true;
        candidate.evidenceAdequate = true;
        candidate.chosenResolution = "Adopt WAL journal mode for SQLite.";
        candidate.rationale = "Unanimous three-agent consensus from Round 1.";

        UserApprovalProof decApproval = approval;
        decApproval.approvalId = "app-dec-1";
        decApproval.targetRecordId = candidate.decisionPointId;

        // Commit as ASSUMPTION: must NOT authorize execution gate!
        auto assumpRes = service.CommitDecisionFromCouncilCandidate(
            candidate, DecisionDisposition::Assumption, decApproval, policyPermit, "cmd-1", "idemp-dec-assump");
        EXPECT(assumpRes.ok);
        std::string const assumpId = assumpRes.value->decisionId;

        auto gate2 = service.EvaluateExecutionGate(projId, epoch, { reqId }, { assumpId });
        EXPECT(!gate2.authorized); // ASSUMPTION fails positive gate!

        // Commit as HARD_LOCK: must authorize execution gate!
        auto lockRes = service.CommitDecisionFromCouncilCandidate(
            candidate, DecisionDisposition::HardLock, decApproval, policyPermit, "cmd-2", "idemp-dec-lock");
        EXPECT_OP(lockRes);
        std::string const lockId = lockRes.value->decisionId;

        auto gate3 = service.EvaluateExecutionGate(projId, epoch, { reqId }, { lockId });
        EXPECT(gate3.authorized);

        // SOFT_DECISION cannot override active non-quarantined HARD_LOCK
        CandidateDecisionOutcome softCand = candidate;
        softCand.chosenResolution = "Attempt to soften journal mode to DELETE.";
        softCand.rationale = "Soft decision attempting override.";

        auto softOverride = service.CommitDecisionFromCouncilCandidate(
            softCand, DecisionDisposition::SoftDecision, decApproval, policyPermit, "cmd-3", "idemp-soft", lockId);
        EXPECT(!softOverride.ok); // Refused! Soft cannot supersede HardLock without quarantine

        // Supersede Decision explicitly through authorized SupersedeDecision
        CandidateDecisionOutcome successorCand = candidate;
        successorCand.chosenResolution = "Update WAL journal mode with synchronous=NORMAL.";
        successorCand.rationale = "Explicitly authorized supersession.";

        auto supRes = service.SupersedeDecision(
            lockId, successorCand, DecisionDisposition::HardLock, decApproval, policyPermit, "cmd-4", "idemp-sup");
        EXPECT(supRes.ok);
        EXPECT(supRes.value->predecessorDecisionId == lockId);

        // Old decision is marked superseded
        EXPECT(service.IsDecisionSuperseded(projId, lockId));
    }

    // ------------------------------------------------------------------
    // Test 8: Research assignment authority record (schema v8 owner record)
    // ------------------------------------------------------------------
    void TestResearchAssignmentAuthority()
    {
        auto tmp = MakeTempTestDir("m3-8");
        TempDirCleanup cleanup{ tmp };
        Storage storage(tmp / "council.db");
        SqliteRequirementDecisionRepository repo(storage);
        RequirementDecisionService service(repo);

        std::string const projId = "proj-research-1";
        std::uint64_t const epoch = 1;
        std::string const ctxDigest = std::string(64, '2');
        // research_assignments references projects(id), so the project must exist.
        storage.BindProject(projId, "Research Project", "C:/Projects/Research");

        // The exact scope strings the coordinator records must pass the same
        // shared English prose gate the service applies. They are asserted from
        // the one definition, not a copy, so a rejected scope fails here rather
        // than silently blocking research at runtime.
        EXPECT(IsEnglishAgentProse(mayasaba::orchestrator::kResearchScopeEn));
        EXPECT(IsEnglishAgentProse(mayasaba::orchestrator::kResearchEvidenceRequirementsEn));
        EXPECT(IsEnglishAgentProse(mayasaba::orchestrator::kResearchBudgetRequirementsEn));

        std::string const question = "Does the module parse input correctly?";
        std::string const scope = "Read-only native web search and fetch only.";
        std::string const idem = "research-idem-1";

        auto first = service.AuthorizeResearchAssignment(
            projId, epoch, ctxDigest, question, scope,
            "Every finding cites its source.", "Ninety seconds for each agent.",
            "cmd-research-1", idem);
        EXPECT_OP(first);
        EXPECT(first.value.has_value());
        EXPECT(!first.duplicate);
        EXPECT(first.value->state == "AUTHORIZED");
        EXPECT(first.value->policyRuleId == "RESEARCH_NATIVE_WEB_READ_ONLY");
        EXPECT(first.value->authorizedScopeDigest.size() == 64);
        std::string const assignmentId = first.value->assignmentId;
        std::string const questionId = first.value->questionId;
        EXPECT(!assignmentId.empty());
        EXPECT(!questionId.empty());

        // Persisted and readable through Storage.
        auto stored = storage.GetResearchAssignment(assignmentId);
        EXPECT(stored.has_value());
        EXPECT(stored->projectId == projId);
        EXPECT(stored->questionEn == question);
        EXPECT(stored->approvedEpoch == epoch);
        EXPECT(stored->authorizedScopeDigest == first.value->authorizedScopeDigest);
        EXPECT(stored->state == "AUTHORIZED");

        // The same idempotency key with the same identity returns the same
        // assignment instead of recording a second one.
        auto duplicate = service.AuthorizeResearchAssignment(
            projId, epoch, ctxDigest, question, scope,
            "Every finding cites its source.", "Ninety seconds for each agent.",
            "cmd-research-2", idem);
        EXPECT(duplicate.ok);
        EXPECT(duplicate.duplicate);
        EXPECT(duplicate.value.has_value());
        EXPECT(duplicate.value->assignmentId == assignmentId);
        EXPECT(duplicate.value->questionId == questionId);
        EXPECT(storage.ListResearchAssignments(projId).size() == 1);

        // A non-English question is refused and nothing is stored.
        auto nonEnglish = service.AuthorizeResearchAssignment(
            projId, epoch, ctxDigest, "Dies ist ein deutscher Text.", scope,
            "Every finding cites its source.", "Ninety seconds for each agent.",
            "cmd-research-3", "research-idem-2");
        EXPECT(!nonEnglish.ok);
        EXPECT(nonEnglish.errorCode == "LANGUAGE_ADMISSION_BLOCKED");
        EXPECT(!nonEnglish.value.has_value());
        EXPECT(storage.ListResearchAssignments(projId).size() == 1);

        // An empty research scope is refused and nothing is stored.
        auto emptyScope = service.AuthorizeResearchAssignment(
            projId, epoch, ctxDigest, question, "",
            "Every finding cites its source.", "Ninety seconds for each agent.",
            "cmd-research-4", "research-idem-3");
        EXPECT(!emptyScope.ok);
        EXPECT(emptyScope.errorCode == "SCHEMA_INVALID");
        EXPECT(storage.ListResearchAssignments(projId).size() == 1);

        // A zero approved epoch is refused and nothing is stored.
        auto zeroEpoch = service.AuthorizeResearchAssignment(
            projId, 0, ctxDigest, question, scope,
            "Every finding cites its source.", "Ninety seconds for each agent.",
            "cmd-research-5", "research-idem-4");
        EXPECT(!zeroEpoch.ok);
        EXPECT(zeroEpoch.errorCode == "EPOCH_INVALID");
        EXPECT(storage.ListResearchAssignments(projId).size() == 1);

        // State changes AUTHORIZED -> CONSUMED are persisted.
        EXPECT(storage.SetResearchAssignmentState(assignmentId, "CONSUMED", UtcTimestampNow()));
        auto consumed = storage.GetResearchAssignment(assignmentId);
        EXPECT(consumed.has_value());
        EXPECT(consumed->state == "CONSUMED");
    }

    // ------------------------------------------------------------------
    // Test 5: Six-step PlanSyncService & Synchronization Barrier (#8)
    // ------------------------------------------------------------------
    void TestSixStepPlanSyncWorkflowAndBarrier()
    {
        auto tmp = MakeTempTestDir("m3-5");
        TempDirCleanup cleanup{ tmp };
        Storage storage(tmp / "council.db");
        SqliteRequirementDecisionRepository decRepo(storage);
        RequirementDecisionService decService(decRepo);
        SqliteCouncilRepository councilRepo(storage);
        CouncilEngine councilEngine(councilRepo);
        SqlitePlanSyncRepository syncRepo(storage);
        PlanSyncService syncService(syncRepo, decService, councilEngine);

        std::string const projId = "proj-sync-1";
        std::uint64_t const epoch = 1;
        // Context Synchronizer records reference projects(id), so the project must exist.
        storage.BindProject(projId, "PlanSync Project", "C:/Projects/PlanSync");

        // Step 1: InitiateEngineeringRequest
        EngineeringRequestInput reqInput;
        reqInput.projectId = projId;
        reqInput.contributionId = "contrib-sync-1";
        reqInput.submissionId = "sub-1";
        reqInput.requestText = "Implement native file watcher with change throttling.";
        reqInput.approvedEpoch = epoch;
        reqInput.projectRootPath = "C:\\Projects\\Test";
        reqInput.operationId = "op-1";
        reqInput.idempotencyKey = "idemp-sync-req";
        reqInput.contributionPersistedConfirmed = true;
        reqInput.projectOpen = true;

        auto step1 = syncService.InitiateEngineeringRequest(reqInput);
        EXPECT(step1.ok);
        std::string const requestId = step1.value->requestId;
        EXPECT(step1.value->currentStep == WorkflowStep::Initiated);

        // Step 2: AssignIntakeToAllThree & SubmitIndependentIntake
        std::array<std::string, 3> sessions{ "sess-h", "sess-k", "sess-c" };
        EXPECT(syncService.AssignIntakeToAllThree(requestId, sessions).ok);

        std::string const snapId = step1.value->requestContext.snapshotId;
        std::string const ctxDig = step1.value->requestContext.contextDigest;

        CliIntakeInput in1{ Cli::Hermes, "sess-h", snapId, ctxDig, { "Watch root directory recursively." }, {}, {}, {}, { "Step 1: Open directory handle." }, {}, {} };
        CliIntakeInput in2{ Cli::KiloCode, "sess-k", snapId, ctxDig, { "Buffer file notifications within one second window." }, {}, {}, {}, { "Step 2: Collect notifications." }, {}, {} };
        CliIntakeInput in3{ Cli::ClaudeCode, "sess-c", snapId, ctxDig, { "Deliver events through message queue." }, {}, {}, {}, { "Step 3: Dispatch queue." }, {}, {} };

        EXPECT_OP(syncService.SubmitIndependentIntake(requestId, in1));
        EXPECT_OP(syncService.SubmitIndependentIntake(requestId, in2));
        EXPECT_OP(syncService.SubmitIndependentIntake(requestId, in3));

        auto step2c = syncService.FinalizeIntakeAndExtractQuestions(requestId);
        EXPECT(step2c.ok);
        EXPECT(step2c.value->currentStep == WorkflowStep::QuestionsResolved);

        // Step 3: AdvancePastQuestionGate (no unresolved questions)
        auto step3 = syncService.AdvancePastQuestionGate(requestId);
        EXPECT(step3.ok);
        EXPECT(step3.value->currentStep == WorkflowStep::QuestionsResolved);

        // Step 4: ConfirmCouncilPointsCompleted via OpenRequiredCouncilPoint
        auto cRes = syncService.OpenRequiredCouncilPoint(
            requestId, council::TriggerClass::LifecycleGate,
            "File watcher architecture", "Which file watcher architecture shall be adopted?",
            {}, std::string(64, '0'));
        EXPECT(cRes.ok);
        std::string const dpId = cRes.point->decisionPointId;
        auto dpOpt = councilRepo.GetDecisionPoint(dpId);
        EXPECT(dpOpt.has_value());
        auto dpRec = *dpOpt;
        dpRec.terminal = true;
        dpRec.terminalOutcome = council::ExternalRoundOutcome::Synthesized;
        std::string err;
        EXPECT(councilRepo.SaveDecisionPoint(dpRec, err));

        auto step4 = syncService.ConfirmCouncilPointsCompleted(requestId);
        EXPECT_OP(step4);
        EXPECT(step4.value->currentStep == WorkflowStep::CouncilCompleted);

        // Prepare approved requirement & hard lock decision for Step 5
        auto reqProp = decService.ProposeRequirement(
            projId, epoch, ctxDig, "contrib-sync-1", "wr-sync-1",
            "REQ-WATCH", "File watcher must buffer file changes.", { "AC: File changes buffered within one second." }, "idemp-rwatch");
        
        UserApprovalProof uapp;
        uapp.approvalId = "uapp-1";
        uapp.commandId = "cmd-uapp";
        uapp.operationId = "op-1";
        uapp.projectId = projId;
        uapp.approvedEpoch = epoch;
        uapp.targetRecordId = reqProp.value->requirementId;
        uapp.targetDigest = reqProp.value->recordDigest;
        uapp.contributionId = "contrib-sync-1";
        uapp.issuedAtUtc = UtcTimestampNow();

        PolicyCheckResult pol{ PolicyVerdict::Permitted, "RULE-OK", "Permitted" };
        auto reqApp = decService.ApproveRequirement(projId, reqProp.value->requirementId, epoch, uapp, pol, "idemp-rwatch-app");
        EXPECT(reqApp.ok);

        CandidateDecisionOutcome cand;
        cand.projectId = projId;
        cand.decisionPointId = dpId;
        cand.roundId = "rnd-sync-1";
        cand.approvedEpoch = epoch;
        cand.contextDigest = ctxDig;
        cand.externalOutcome = "SYNTHESIZED";
        cand.evidenceIds = { "EVID-1" };
        cand.allPositiveGatesPassed = true;
        cand.evidenceAdequate = true;
        cand.chosenResolution = "Adopt one second buffer window.";
        cand.rationale = "Prevents interface lockup during file modifications.";

        UserApprovalProof uappDec = uapp;
        uappDec.approvalId = "uapp-dec-1";
        uappDec.targetRecordId = cand.decisionPointId;

        auto decLock = decService.CommitDecisionFromCouncilCandidate(
            cand, DecisionDisposition::HardLock, uappDec, pol, "cmd-lock", "idemp-dlock");
        EXPECT(decLock.ok);

        // Step 5: AuthorizePlanAndBuildGraph
        AuthorizePlanInput authPlan;
        authPlan.expectedEpoch = epoch;
        authPlan.workScopeNormalized = "File watcher implementation and unit testing";
        authPlan.approvedRequirementIds = { reqApp.value->requirementId };
        authPlan.decisionIds = { decLock.value->decisionId };
        authPlan.policyCheck = pol;
        authPlan.authorizationCommandId = "auth-cmd-1";
        authPlan.workRequestIdempotencyKey = "idemp-wr-1";

        TaskContractDraftInput t1;
        t1.titleEn = "Implement FileWatcher native class.";
        t1.scopeEn = "Write FileWatcher.h and FileWatcher.cpp.";
        t1.assignedCli = Cli::KiloCode;
        t1.requirementIds = { reqApp.value->requirementId };
        t1.decisionIds = { decLock.value->decisionId };
        t1.acceptanceOracles = { "ORACLE: Unit test pass confirmation." };
        authPlan.taskContracts.push_back(t1);

        auto step5 = syncService.AuthorizePlanAndBuildGraph(requestId, authPlan);
        EXPECT_OP(step5);
        EXPECT(step5.value->currentStep == WorkflowStep::PlanAuthorized);
        EXPECT(step5.value->graphRevision.has_value());

        // Step 6: OpenPlanSyncBarrier
        auto barRes = syncService.OpenPlanSyncBarrier(requestId, sessions);
        EXPECT(barRes.ok);
        std::string const barrierId = barRes.value->barrierId;
        EXPECT(barRes.value->state == BarrierState::Waiting);

        // The plan snapshot is now an owning Context Synchronizer record, not only a
        // field inside engineering_requests.payload_json.
        auto const persistedSnap =
            storage.LoadContextSnapshotByDigest(projId, epoch, barRes.value->contextDigest);
        EXPECT(persistedSnap.has_value());
        EXPECT(persistedSnap->snapshotId == barRes.value->contextSnapshotId);
        EXPECT(persistedSnap->graphRevision == barRes.value->graphRevision);
        EXPECT(persistedSnap->contextVersion > 0);
        EXPECT(persistedSnap->contextDigest == barRes.value->contextDigest);
        EXPECT(persistedSnap->state == "FROZEN");
        EXPECT(persistedSnap->coverageResult == "COMPLETE");
        auto const owningAtOpen =
            storage.QueryContextBarrier(projId, epoch, barRes.value->contextDigest);
        EXPECT(owningAtOpen.snapshotFound);
        EXPECT(owningAtOpen.snapshotValid);
        EXPECT(owningAtOpen.completeCoverage);
        EXPECT(!owningAtOpen.allApplied);
        EXPECT(owningAtOpen.missingOrStaleClis.size() == 3);
        EXPECT(storage.LoadContextApplicationsForSnapshot(barRes.value->contextSnapshotId).empty());

        // Task leases must be blocked while barrier is waiting
        auto readiness1 = syncService.EvaluateReadinessForTaskLeases(requestId);
        EXPECT(!readiness1.readyForTaskLeases);
        EXPECT(readiness1.pendingOrMismatchedClis.size() == 3);

        std::uint64_t const gRev = barRes.value->graphRevision;
        std::string const planDig = barRes.value->contextDigest;

        // Apply 2 of 3 participants
        PlanApplicationReceipt rcpt1{ "rcpt-h", barrierId, Cli::Hermes, "sess-h", epoch, gRev, planDig, false, false, {}, UtcTimestampNow() };
        PlanApplicationReceipt rcpt2{ "rcpt-k", barrierId, Cli::KiloCode, "sess-k", epoch, gRev, planDig, false, false, {}, UtcTimestampNow() };
        EXPECT(syncService.RecordPlanApplication(rcpt1).ok);
        EXPECT(syncService.RecordPlanApplication(rcpt2).ok);

        // Two verified receipts -> two owning APPLIED applications, barrier incomplete.
        auto const appsAfterTwo =
            storage.LoadContextApplicationsForSnapshot(barRes.value->contextSnapshotId);
        EXPECT(appsAfterTwo.size() == 2);
        for (auto const& app : appsAfterTwo) EXPECT(app.state == "APPLIED");
        EXPECT(appsAfterTwo[0].cliKey == "hermes");
        EXPECT(appsAfterTwo[1].cliKey == "kilo-code");
        auto const barrierAfterTwo = storage.QueryContextBarrier(projId, epoch, planDig);
        EXPECT(barrierAfterTwo.snapshotFound);
        EXPECT(barrierAfterTwo.snapshotValid);
        EXPECT(barrierAfterTwo.completeCoverage);
        EXPECT(!barrierAfterTwo.allApplied);
        EXPECT(barrierAfterTwo.missingOrStaleClis.size() == 1);
        EXPECT(barrierAfterTwo.missingOrStaleClis[0] == "claude-code");

        auto readiness2 = syncService.EvaluateReadinessForTaskLeases(requestId);
        EXPECT(!readiness2.readyForTaskLeases);
        EXPECT(readiness2.pendingOrMismatchedClis.size() == 1);
        EXPECT(readiness2.pendingOrMismatchedClis[0] == Cli::ClaudeCode);

        // 3rd participant submits transport ACK only -> must be REFUSED!
        PlanApplicationReceipt ackOnly{ "ack-c", barrierId, Cli::ClaudeCode, "sess-c", epoch, gRev, planDig, true, false, {}, UtcTimestampNow() };
        auto ackRes = syncService.RecordPlanApplication(ackOnly);
        EXPECT(!ackRes.ok); // Transport ACK is refused!
        // A refused receipt creates no owning application record.
        EXPECT(storage.LoadContextApplicationsForSnapshot(barRes.value->contextSnapshotId).size() == 2);
        EXPECT(!storage.QueryContextBarrier(projId, epoch, planDig).allApplied);

        // 3rd participant submits verified plan application receipt
        PlanApplicationReceipt rcpt3{ "rcpt-c", barrierId, Cli::ClaudeCode, "sess-c", epoch, gRev, planDig, false, false, {}, UtcTimestampNow() };
        auto fullSyncRes = syncService.RecordPlanApplication(rcpt3);
        EXPECT(fullSyncRes.ok);
        EXPECT(fullSyncRes.value->state == BarrierState::Satisfied || fullSyncRes.value->state == BarrierState::Released);

        // Three verified receipts -> three owning APPLIED applications, barrier satisfied.
        auto const appsAfterThree =
            storage.LoadContextApplicationsForSnapshot(barRes.value->contextSnapshotId);
        EXPECT(appsAfterThree.size() == 3);
        for (auto const& app : appsAfterThree) EXPECT(app.state == "APPLIED");
        EXPECT(appsAfterThree[0].cliKey == "claude-code");
        auto const owningAfterThree = storage.QueryContextBarrier(projId, epoch, planDig);
        EXPECT(owningAfterThree.snapshotValid);
        EXPECT(owningAfterThree.completeCoverage);
        EXPECT(owningAfterThree.allApplied);
        // The owning context snapshot remains singular after later request saves.
        EXPECT(storage.LoadContextSnapshots(projId).size() == 1);

        // Now all 3 CLIs are synchronized on (approvedEpoch, graphRevision, contextDigest) -> Task leases ready!
        auto readinessFinal = syncService.EvaluateReadinessForTaskLeases(requestId);
        EXPECT(readinessFinal.readyForTaskLeases);
        EXPECT(readinessFinal.pendingOrMismatchedClis.empty());

        // Epoch or plan change invalidates the owning context records with the barrier.
        auto const invalidated = syncService.InvalidateForEpochOrPlanChange(
            requestId, "Approved epoch changed during test.");
        EXPECT(invalidated.ok);

        auto const staleSnap = storage.LoadContextSnapshot(barRes.value->contextSnapshotId);
        EXPECT(staleSnap.has_value());
        EXPECT(staleSnap->state == "STALE");
        EXPECT(staleSnap->errorMessage == "Approved epoch changed during test.");
        for (auto const& app : storage.LoadContextApplicationsForSnapshot(barRes.value->contextSnapshotId))
        {
            EXPECT(app.state == "STALE");
            EXPECT(app.errorMessage == "Approved epoch changed during test.");
        }
        auto const staleBarrier = storage.QueryContextBarrier(projId, epoch, planDig);
        EXPECT(staleBarrier.snapshotFound);
        EXPECT(!staleBarrier.snapshotValid);
        EXPECT(!staleBarrier.allApplied);
        EXPECT(staleBarrier.missingOrStaleClis.size() == 3);
        EXPECT(!syncService.EvaluateReadinessForTaskLeases(requestId).readyForTaskLeases);
    }

    // ------------------------------------------------------------------
    // Test 5b: Context Synchronizer ownership, idempotency and barrier
    // ------------------------------------------------------------------
    void TestContextSynchronizerOwnershipAndBarrier()
    {
        InMemoryPlanSyncRepository repo;
        ContextSynchronizer context(repo);
        std::string const projId = "proj-context-1";

        auto makeSnapshot = [&](std::string id, std::uint64_t epoch,
                                std::string graphDigest, std::string coverage) {
            PlanContextSnapshot snapshot;
            snapshot.snapshotId = std::move(id);
            snapshot.projectId = projId;
            snapshot.requestId = "req-" + snapshot.snapshotId;
            snapshot.approvedEpoch = epoch;
            snapshot.graphRevision = 1;
            snapshot.graphDigest = std::move(graphDigest);
            snapshot.coverageResult = std::move(coverage);
            snapshot.requirementIds = { "REQ-C1" };
            snapshot.decisionIds = { "DEC-C1" };
            snapshot.taskContractDigests = { "tc-C1" };
            return snapshot;
        };
        auto recordApplication = [&](PlanContextSnapshot const& snapshot, Cli cli,
                                     std::string sessionId, std::string envelopeId) {
            ContextApplicationRequest request;
            request.barrierId = "barrier-" + snapshot.snapshotId;
            request.snapshotId = snapshot.snapshotId;
            request.projectId = snapshot.projectId;
            request.approvedEpoch = snapshot.approvedEpoch;
            request.contextDigest = snapshot.contextDigest;
            request.cliKey = gateway::CliKey(cli);
            request.sessionId = std::move(sessionId);
            request.envelopeId = std::move(envelopeId);
            request.observationMethod = "controller-verified test receipt";
            request.appliedAtUtc = "2026-12-09T00:00:00.000Z";
            return context.RecordApplication(request);
        };

        // Snapshot registration is immutable and idempotent by digest.
        PlanContextSnapshot const requested =
            makeSnapshot("snap-ctx-1", 1, "graph-1", "COMPLETE");
        auto const registered = context.RegisterSnapshot(requested);
        EXPECT(registered.ok);
        EXPECT(!registered.duplicate);
        EXPECT(registered.value.has_value());
        EXPECT(registered.value->contextVersion == 1);
        EXPECT(registered.value->state == "FROZEN");
        EXPECT(registered.value->coverageResult == "COMPLETE");
        EXPECT(registered.value->contextDigest.size() == 64);
        EXPECT(registered.value->canonicalPayload.find("snap-ctx-1") != std::string::npos);
        std::string const digest1 = registered.value->contextDigest;

        auto const registeredAgain = context.RegisterSnapshot(requested);
        EXPECT(registeredAgain.ok);
        EXPECT(registeredAgain.duplicate);
        EXPECT(registeredAgain.value->snapshotId == registered.value->snapshotId);
        EXPECT(registeredAgain.value->contextDigest == digest1);
        EXPECT(registeredAgain.value->contextVersion == 1);
        EXPECT(context.LoadSnapshots(projId).size() == 1);

        // Application receipts are keyed per CLI and session. Repeating the same
        // identity updates its mutable fields; a distinct session is a distinct row.
        auto const hermes1 =
            recordApplication(*registered.value, Cli::Hermes, "sess-h", "rcpt-h1");
        EXPECT(hermes1.ok);
        auto const hermesRetry =
            recordApplication(*registered.value, Cli::Hermes, "sess-h", "rcpt-h2");
        EXPECT(hermesRetry.ok);
        auto apps = context.LoadApplications(registered.value->snapshotId);
        EXPECT(apps.size() == 1);
        EXPECT(apps[0].applicationId == "barrier-snap-ctx-1:hermes:sess-h");
        EXPECT(apps[0].envelopeId == "rcpt-h2");
        EXPECT(apps[0].state == "APPLIED");
        EXPECT(recordApplication(*registered.value, Cli::Hermes, "sess-h-alt", "rcpt-h3").ok);
        EXPECT(context.LoadApplications(registered.value->snapshotId).size() == 2);

        // Barrier requires all three CLIs; partial coverage never reads ready.
        auto barrier1 = context.EvaluateBarrier(projId, 1, digest1);
        EXPECT(barrier1.queried);
        EXPECT(barrier1.snapshotFound);
        EXPECT(barrier1.snapshotValid);
        EXPECT(barrier1.completeCoverage);
        EXPECT(!barrier1.allApplied);
        EXPECT(barrier1.missingOrStaleClis.size() == 2);
        EXPECT(!context.AllThreeApplied(projId, 1, digest1));

        EXPECT(recordApplication(*registered.value, Cli::KiloCode, "sess-k", "rcpt-k").ok);
        auto barrier2 = context.EvaluateBarrier(projId, 1, digest1);
        EXPECT(!barrier2.allApplied);
        EXPECT(barrier2.missingOrStaleClis.size() == 1);
        EXPECT(barrier2.missingOrStaleClis[0] == "claude-code");

        EXPECT(recordApplication(*registered.value, Cli::ClaudeCode, "sess-c", "rcpt-c").ok);
        auto const barrier3 = context.EvaluateBarrier(projId, 1, digest1);
        EXPECT(barrier3.allApplied);
        EXPECT(barrier3.missingOrStaleClis.empty());
        EXPECT(context.AllThreeApplied(projId, 1, digest1));

        // A PARTIAL snapshot cannot satisfy a complete-context gate even when
        // every CLI has an APPLIED receipt.
        auto const partial = context.RegisterSnapshot(
            makeSnapshot("snap-ctx-2", 2, "graph-2", "PARTIAL"));
        EXPECT(partial.ok);
        std::string const partialDigest = partial.value->contextDigest;
        EXPECT(recordApplication(*partial.value, Cli::Hermes, "p-h", "p-rcpt-h").ok);
        EXPECT(recordApplication(*partial.value, Cli::KiloCode, "p-k", "p-rcpt-k").ok);
        EXPECT(recordApplication(*partial.value, Cli::ClaudeCode, "p-c", "p-rcpt-c").ok);
        auto const partialBarrier = context.EvaluateBarrier(projId, 2, partialDigest);
        EXPECT(partialBarrier.snapshotFound);
        EXPECT(partialBarrier.snapshotValid);
        EXPECT(!partialBarrier.completeCoverage);
        EXPECT(partialBarrier.missingOrStaleClis.empty());
        EXPECT(!partialBarrier.allApplied);
        EXPECT(!context.AllThreeApplied(projId, 2, partialDigest));

        // Epoch or plan change invalidates the owning records for that epoch only.
        auto const invalidated =
            context.InvalidateForEpochOrPlanChange(projId, 1, "approved epoch changed");
        EXPECT(invalidated.ok);
        EXPECT(invalidated.snapshotsInvalidated == 1);
        auto const staleSnapshot = context.LoadSnapshot(registered.value->snapshotId);
        EXPECT(staleSnapshot.has_value());
        EXPECT(staleSnapshot->state == "STALE");
        EXPECT(staleSnapshot->errorMessage == "approved epoch changed");
        for (auto const& app : context.LoadApplications(registered.value->snapshotId))
        {
            EXPECT(app.state == "STALE");
            EXPECT(app.errorMessage == "approved epoch changed");
        }
        EXPECT(!context.EvaluateBarrier(projId, 1, digest1).allApplied);
        // The other epoch's snapshot is unaffected, but it is still PARTIAL.
        auto const otherEpoch = context.EvaluateBarrier(projId, 2, partialDigest);
        EXPECT(otherEpoch.snapshotFound);
        EXPECT(!otherEpoch.allApplied);

        // A stale context is rejected rather than reused.
        auto const staleApplication =
            recordApplication(*registered.value, Cli::Hermes, "sess-h-new", "rcpt-stale");
        EXPECT(!staleApplication.ok);
        EXPECT(staleApplication.errorCode == "STALE_CONTEXT");

        // A successor plan in the same epoch gets its own version, and a plan
        // change invalidates it without reviving the stale predecessor.
        auto const successor = context.RegisterSnapshot(
            makeSnapshot("snap-ctx-1b", 1, "graph-1b", "COMPLETE"));
        EXPECT(successor.ok);
        EXPECT(successor.value->contextVersion == 2);
        EXPECT(recordApplication(*successor.value, Cli::Hermes, "succ-h", "succ-rcpt").ok);
        auto const planInvalidated =
            context.InvalidateForEpochOrPlanChange(projId, 1, "authorized plan changed");
        EXPECT(planInvalidated.ok);
        EXPECT(planInvalidated.snapshotsInvalidated == 1);
        auto const successorStored = context.LoadSnapshot(successor.value->snapshotId);
        EXPECT(successorStored.has_value());
        EXPECT(successorStored->state == "STALE");
        EXPECT(!context.EvaluateBarrier(projId, 1, successor.value->contextDigest).allApplied);

        // Unknown context state fails closed: not found, not ready.
        auto const unknown = context.EvaluateBarrier(projId, 99, "no-such-digest");
        EXPECT(unknown.queried);
        EXPECT(!unknown.snapshotFound);
        EXPECT(!unknown.allApplied);
        EXPECT(!unknown.reasonEn.empty());
        EXPECT(!context.AllThreeApplied(projId, 99, "no-such-digest"));
    }

    // ------------------------------------------------------------------
    // Test 5c: context coverage is derived from manifest evidence, never assumed
    // ------------------------------------------------------------------
    void TestContextCoverageIsDerived()
    {
        InMemoryPlanSyncRepository repo;
        ContextSynchronizer context(repo);

        auto baseSnapshot = [](std::string project, std::string id) {
            PlanContextSnapshot s;
            s.projectId = std::move(project);
            s.snapshotId = std::move(id);
            s.requestId = "req-" + s.snapshotId;
            s.approvedEpoch = 1;
            s.graphRevision = 1;
            s.graphDigest = "graph-cov";
            s.requirementIds = { "REQ-COV" };
            s.decisionIds = { "DEC-COV" };
            s.taskContractDigests = { "tc-COV" };
            return s;
        };

        // An unobserved source set is UNKNOWN, not COMPLETE.
        {
            PlanContextSnapshot empty;
            empty.projectId = "proj-cov-empty";
            empty.requestId = "req-empty";
            empty.approvedEpoch = 1;
            empty.graphRevision = 1;
            auto const reg = context.RegisterSnapshot(empty);
            EXPECT(reg.ok);
            EXPECT(reg.value->coverageResult == "UNKNOWN");
        }

        // A well-formed manifest matching the referenced sources is COMPLETE.
        {
            auto const reg = context.RegisterSnapshot(baseSnapshot("proj-cov-a", "snap-cov-a"));
            EXPECT(reg.ok);
            EXPECT(reg.value->coverageResult == "COMPLETE");
        }

        // A caller's malformed manifest is replaced by the controller-derived one;
        // a malformed stored manifest is covered by the barrier case below.
        {
            auto s = baseSnapshot("proj-cov-b", "snap-cov-b");
            s.sourceManifestJson = "{not json";
            auto const reg = context.RegisterSnapshot(s);
            EXPECT(reg.ok);
            EXPECT(reg.value->coverageResult == "COMPLETE");
            EXPECT(reg.value->sourceManifestJson.find("graph-cov") != std::string::npos);
        }

        // A caller-supplied manifest is not trusted: the controller derives and
        // stores the manifest from the snapshot's own references.
        {
            auto s = baseSnapshot("proj-cov-c", "snap-cov-c");
            s.sourceManifestJson = "[{\"id\":\"other\",\"kind\":\"graph\"}]";
            s.coverageResult = "COMPLETE";
            auto const reg = context.RegisterSnapshot(s);
            EXPECT(reg.ok);
            EXPECT(reg.value->coverageResult == "COMPLETE");
            EXPECT(reg.value->sourceManifestJson.find("graph-cov") != std::string::npos);
        }

        // Omitted dependencies degrade a matching manifest to PARTIAL.
        {
            auto s = baseSnapshot("proj-cov-d", "snap-cov-d");
            s.omittedDependenciesJson = "[\"dep-omitted\"]";
            s.coverageResult = "COMPLETE";
            auto const reg = context.RegisterSnapshot(s);
            EXPECT(reg.ok);
            EXPECT(reg.value->coverageResult == "PARTIAL");
        }

        // A more conservative caller label is preserved.
        {
            auto s = baseSnapshot("proj-cov-e", "snap-cov-e");
            s.coverageResult = "PARTIAL";
            auto const reg = context.RegisterSnapshot(s);
            EXPECT(reg.ok);
            EXPECT(reg.value->coverageResult == "PARTIAL");
        }

        // An unregistered label is not a coverage claim; it reads as UNKNOWN.
        {
            auto s = baseSnapshot("proj-cov-f", "snap-cov-f");
            s.coverageResult = "TOTALLY_FINE";
            auto const reg = context.RegisterSnapshot(s);
            EXPECT(reg.ok);
            EXPECT(reg.value->coverageResult == "UNKNOWN");
        }

        // The barrier re-derives coverage: a stored COMPLETE label cannot satisfy
        // the gate when the stored manifest does not prove it, even with all three
        // APPLIED receipts.
        auto seedBarrier = [&](std::string const& proj, std::uint64_t epoch,
                               std::string manifest) {
            PlanContextSnapshot seeded = baseSnapshot(proj, "snap-" + proj);
            seeded.approvedEpoch = epoch;
            seeded.contextVersion = 1;
            seeded.state = "FROZEN";
            seeded.coverageResult = "COMPLETE";
            seeded.sourceManifestJson = std::move(manifest);
            auto const digest = ContextSynchronizer::ComputeSnapshotDigest(seeded);
            EXPECT(digest.has_value());
            seeded.contextDigest = *digest;
            std::string err;
            EXPECT(repo.CreateContextSnapshot(seeded, err));
            for (char const* cli : { "hermes", "kilo-code", "claude-code" })
            {
                ContextApplicationRequest req;
                req.barrierId = "barrier-" + proj;
                req.snapshotId = seeded.snapshotId;
                req.projectId = proj;
                req.approvedEpoch = epoch;
                req.contextDigest = seeded.contextDigest;
                req.cliKey = cli;
                req.sessionId = std::string("sess-") + cli;
                req.envelopeId = std::string("rcpt-") + cli;
                req.observationMethod = "controller-verified test receipt";
                req.appliedAtUtc = "2026-12-16T00:00:00.000Z";
                EXPECT(context.RecordApplication(req).ok);
            }
            auto const barrier = context.EvaluateBarrier(proj, epoch, seeded.contextDigest);
            EXPECT(barrier.snapshotFound);
            EXPECT(barrier.snapshotValid);
            EXPECT(!barrier.completeCoverage);
            EXPECT(!barrier.allApplied);
            EXPECT(!context.AllThreeApplied(proj, epoch, seeded.contextDigest));
        };
        seedBarrier("proj-cov-seeded", 3, "not json");
        // Well-formed, but it lists only the graph: coverage is PARTIAL, not COMPLETE.
        seedBarrier("proj-cov-seeded-2", 4, "[{\"id\":\"graph-cov\",\"kind\":\"graph\"}]");

        auto recordThreeApplications = [](ContextSynchronizer& sync,
                                          PlanContextSnapshot const& snapshot) {
            for (char const* cli : { "hermes", "kilo-code", "claude-code" })
            {
                ContextApplicationRequest req;
                req.barrierId = "barrier-" + snapshot.snapshotId;
                req.snapshotId = snapshot.snapshotId;
                req.projectId = snapshot.projectId;
                req.approvedEpoch = snapshot.approvedEpoch;
                req.contextDigest = snapshot.contextDigest;
                req.cliKey = cli;
                req.sessionId = std::string("sess-") + cli;
                req.envelopeId = std::string("rcpt-") + cli;
                req.observationMethod = "controller-verified test receipt";
                req.appliedAtUtc = "2026-12-16T00:00:00.000Z";
                EXPECT(sync.RecordApplication(req).ok);
            }
        };

        // A storage reload carries the digest payload, the manifest and the
        // label, but not the individual reference fields. Rebuilding that exact
        // shape from a genuine registration is the only honest way to exercise
        // the reloaded-row path: the payload is controller-produced, never
        // hand-written, and the label is the untrusted claim under test.
        auto reloadedProjection = [](PlanContextSnapshot const& registered,
                                     std::string manifest) {
            PlanContextSnapshot reloaded = registered;
            reloaded.graphDigest.clear();
            reloaded.requirementIds.clear();
            reloaded.decisionIds.clear();
            reloaded.taskContractDigests.clear();
            reloaded.sourceManifestJson = std::move(manifest);
            reloaded.coverageResult = "COMPLETE";
            return reloaded;
        };

        // Each case asserts the pure derivation, the repository projection and
        // the validated barrier. `manifest` empty means "the controller-derived
        // manifest". Three APPLIED receipts are recorded so readiness depends
        // only on coverage.
        auto expectReloaded = [&](std::string const& proj, std::string manifest,
                                  std::string const& expectedLabel, bool expectReady) {
            InMemoryPlanSyncRepository originRepo;
            ContextSynchronizer origin(originRepo);
            auto const registered =
                origin.RegisterSnapshot(baseSnapshot(proj, "snap-" + proj));
            EXPECT(registered.ok);
            PlanContextSnapshot reloaded = reloadedProjection(
                *registered.value,
                manifest.empty() ? registered.value->sourceManifestJson : manifest);

            InMemoryPlanSyncRepository reloadRepo;
            std::string err;
            EXPECT(reloadRepo.CreateContextSnapshot(reloaded, err));
            EXPECT(EvaluateSnapshotCoverage(reloaded).label == expectedLabel);

            ContextSynchronizer reloadContext(reloadRepo);
            recordThreeApplications(reloadContext, reloaded);

            auto const projection =
                reloadRepo.QueryContextBarrier(proj, 1, reloaded.contextDigest);
            EXPECT(projection.snapshotFound);
            EXPECT(projection.completeCoverage == expectReady);
            EXPECT(projection.allApplied == expectReady);

            auto const barrier =
                reloadContext.EvaluateBarrier(proj, 1, reloaded.contextDigest);
            EXPECT(barrier.completeCoverage == expectReady);
            EXPECT(barrier.allApplied == expectReady);
            EXPECT(reloadContext.AllThreeApplied(proj, 1, reloaded.contextDigest) == expectReady);
        };

        // Positive control: the payload recovers the identities, so a genuinely
        // complete reloaded row still reads COMPLETE. A mutation that always
        // returns UNKNOWN for reloaded rows fails here, which is what lets the
        // negative cases below mean "bad evidence" instead of "no evidence".
        expectReloaded("proj-cov-r-ok", "", "COMPLETE", true);

        // Reordered but equivalent: the manifest is a set, so order is not
        // identity. A mutation comparing raw manifest strings fails here.
        expectReloaded("proj-cov-r-reordered",
            "[{\"id\":\"tc-COV\",\"kind\":\"task-contract\"},"
            "{\"id\":\"DEC-COV\",\"kind\":\"decision\"},"
            "{\"id\":\"REQ-COV\",\"kind\":\"requirement\"},"
            "{\"id\":\"graph-cov\",\"kind\":\"graph\"}]",
            "COMPLETE", true);

        // Valid JSON that is not a source list. a474a6c accepted any non-empty
        // canonical JSON when the reference fields were absent; a mutation
        // reverting to the bare `manifest != "[]"` check fails these.
        expectReloaded("proj-cov-r-object", "{}", "PARTIAL", false);
        expectReloaded("proj-cov-r-null", "null", "PARTIAL", false);
        expectReloaded("proj-cov-r-scalar-array", "[1]", "PARTIAL", false);
        expectReloaded("proj-cov-r-missing-id",
            "[{\"kind\":\"graph\"},{\"id\":\"tc-COV\",\"kind\":\"task-contract\"}]",
            "PARTIAL", false);
        expectReloaded("proj-cov-r-unknown-kind",
            "[{\"id\":\"graph-cov\",\"kind\":\"mystery\"},"
            "{\"id\":\"tc-COV\",\"kind\":\"task-contract\"}]",
            "PARTIAL", false);
        expectReloaded("proj-cov-r-empty-id",
            "[{\"id\":\"\",\"kind\":\"graph\"},"
            "{\"id\":\"tc-COV\",\"kind\":\"task-contract\"}]",
            "PARTIAL", false);
        expectReloaded("proj-cov-r-duplicate",
            "[{\"id\":\"graph-cov\",\"kind\":\"graph\"},"
            "{\"id\":\"graph-cov\",\"kind\":\"graph\"},"
            "{\"id\":\"tc-COV\",\"kind\":\"task-contract\"}]",
            "PARTIAL", false);

        // Graph only: a mutation dropping the task-contract requirement fails.
        expectReloaded("proj-cov-r-graph-only",
            "[{\"id\":\"graph-cov\",\"kind\":\"graph\"}]", "PARTIAL", false);

        // Plausible and well-formed, but it does not match the references the
        // committed payload carries. A mutation that trusts the manifest
        // without comparing it to recovered identities fails here.
        expectReloaded("proj-cov-r-mismatch",
            "[{\"id\":\"graph-other\",\"kind\":\"graph\"},"
            "{\"id\":\"REQ-COV\",\"kind\":\"requirement\"},"
            "{\"id\":\"DEC-COV\",\"kind\":\"decision\"},"
            "{\"id\":\"tc-COV\",\"kind\":\"task-contract\"}]",
            "PARTIAL", false);

        // A payload that no longer hashes to the snapshot digest is not
        // evidence. A mutation skipping the digest comparison fails here.
        {
            InMemoryPlanSyncRepository originRepo;
            ContextSynchronizer origin(originRepo);
            auto const registered = origin.RegisterSnapshot(
                baseSnapshot("proj-cov-r-tamper", "snap-cov-r-tamper"));
            EXPECT(registered.ok);
            PlanContextSnapshot reloaded = reloadedProjection(
                *registered.value, registered.value->sourceManifestJson);
            auto const at = reloaded.canonicalPayload.find("graph-cov");
            EXPECT(at != std::string::npos);
            reloaded.canonicalPayload.replace(at, 9, "graph-XXX");
            EXPECT(EvaluateSnapshotCoverage(reloaded).label == "UNKNOWN");
        }

        // No payload and no reference fields: nothing ties the manifest to this
        // snapshot, so it is UNKNOWN rather than complete.
        {
            InMemoryPlanSyncRepository originRepo;
            ContextSynchronizer origin(originRepo);
            auto const registered = origin.RegisterSnapshot(
                baseSnapshot("proj-cov-r-no-payload", "snap-cov-r-no-payload"));
            EXPECT(registered.ok);
            PlanContextSnapshot reloaded = reloadedProjection(
                *registered.value, registered.value->sourceManifestJson);
            reloaded.canonicalPayload.clear();
            EXPECT(EvaluateSnapshotCoverage(reloaded).label == "UNKNOWN");
        }

        // An unreadable omitted-dependency record is UNKNOWN, never read as
        // "nothing was omitted"; a recorded omission is PARTIAL.
        {
            InMemoryPlanSyncRepository originRepo;
            ContextSynchronizer origin(originRepo);
            auto const registered = origin.RegisterSnapshot(
                baseSnapshot("proj-cov-r-omitted", "snap-cov-r-omitted"));
            EXPECT(registered.ok);
            PlanContextSnapshot reloaded = reloadedProjection(
                *registered.value, registered.value->sourceManifestJson);
            reloaded.omittedDependenciesJson = "{not json";
            EXPECT(EvaluateSnapshotCoverage(reloaded).label == "UNKNOWN");
            reloaded.omittedDependenciesJson = "[\"dep-1\"]";
            EXPECT(EvaluateSnapshotCoverage(reloaded).label == "PARTIAL");
        }

        // A snapshot whose own references are defective is PARTIAL even though
        // the manifest derived from them is well-formed.
        {
            auto s = baseSnapshot("proj-cov-g-dup", "snap-cov-g-dup");
            s.requirementIds = { "REQ-COV", "REQ-COV" };
            auto const reg = context.RegisterSnapshot(s);
            EXPECT(reg.ok);
            EXPECT(reg.value->coverageResult == "PARTIAL");
        }
        {
            auto s = baseSnapshot("proj-cov-g-nograph", "snap-cov-g-nograph");
            s.graphDigest.clear();
            auto const reg = context.RegisterSnapshot(s);
            EXPECT(reg.ok);
            EXPECT(reg.value->coverageResult == "PARTIAL");
        }
        {
            auto s = baseSnapshot("proj-cov-g-notask", "snap-cov-g-notask");
            s.taskContractDigests.clear();
            auto const reg = context.RegisterSnapshot(s);
            EXPECT(reg.ok);
            EXPECT(reg.value->coverageResult == "PARTIAL");
        }
        {
            auto s = baseSnapshot("proj-cov-g-unknown", "snap-cov-g-unknown");
            s.coverageResult = "UNKNOWN";
            auto const reg = context.RegisterSnapshot(s);
            EXPECT(reg.ok);
            EXPECT(reg.value->coverageResult == "UNKNOWN");
        }

        // Coverage is stored state of an immutable record, so a re-registration
        // that would change it is an explicit identity conflict rather than a
        // silent merge. The stored record is untouched.
        {
            auto const first = context.RegisterSnapshot(
                baseSnapshot("proj-cov-h-conflict", "snap-cov-h-conflict"));
            EXPECT(first.ok);
            auto narrower = baseSnapshot("proj-cov-h-conflict", "snap-cov-h-conflict");
            narrower.coverageResult = "PARTIAL";
            auto const second = context.RegisterSnapshot(narrower);
            EXPECT(!second.ok);
            EXPECT(second.errorCode == "CONTEXT_IDENTITY_CONFLICT");
            auto const stored = context.LoadSnapshot(first.value->snapshotId);
            EXPECT(stored.has_value());
            EXPECT(stored->coverageResult == "COMPLETE");
        }

        // ------------------------------------------------------------------
        // The SQLite projection is the shape production actually reloads.
        // ------------------------------------------------------------------
        {
            auto tmp = MakeTempTestDir("m3-9");
            TempDirCleanup cleanup{ tmp };
            Storage storage(tmp / "coverage.db");
            SqlitePlanSyncRepository sqliteRepo(storage);
            ContextSynchronizer sqliteContext(sqliteRepo);

            // Positive control through Storage: a genuine registration and all
            // three receipts still read ready after a real reload.
            std::string const goodProject = "proj-cov-sqlite-good";
            storage.BindProject(goodProject, "Coverage SQLite Good", "C:/Projects/CoverageGood");
            auto const good = sqliteContext.RegisterSnapshot(
                baseSnapshot(goodProject, "snap-cov-sqlite-good"));
            EXPECT(good.ok);
            recordThreeApplications(sqliteContext, *good.value);
            auto const goodBarrier =
                sqliteContext.EvaluateBarrier(goodProject, 1, good.value->contextDigest);
            EXPECT(goodBarrier.snapshotFound);
            EXPECT(goodBarrier.completeCoverage);
            EXPECT(goodBarrier.allApplied);
            EXPECT(sqliteRepo.QueryContextBarrier(goodProject, 1, good.value->contextDigest).allApplied);

            // Malformed evidence stored under a COMPLETE label is refused by
            // both the validated barrier and the repository projection. Each
            // case is a distinct project because a snapshot identity is
            // per-project. A `manifest` left empty uses the controller-derived
            // one, so the omitted-dependency case isolates its own cause.
            struct BadEvidenceCase
            {
                char const* name;
                char const* manifest;
                char const* omitted;
            };
            BadEvidenceCase const badCases[] = {
                { "object", "{}", "[]" },
                { "duplicate",
                  "[{\"id\":\"graph-cov\",\"kind\":\"graph\"},"
                  "{\"id\":\"graph-cov\",\"kind\":\"graph\"},"
                  "{\"id\":\"tc-COV\",\"kind\":\"task-contract\"}]",
                  "[]" },
                { "empty-id",
                  "[{\"id\":\"\",\"kind\":\"graph\"},"
                  "{\"id\":\"tc-COV\",\"kind\":\"task-contract\"}]",
                  "[]" },
                { "omitted-invalid", "", "{not json" },
            };
            for (auto const& bad : badCases)
            {
                std::string const badName = bad.name;
                std::string const badProject = "proj-cov-sqlite-bad-" + badName;
                storage.BindProject(badProject, "Coverage SQLite Bad",
                    "C:/Projects/CoverageBad-" + badName);
                InMemoryPlanSyncRepository originRepo;
                ContextSynchronizer origin(originRepo);
                auto const registered = origin.RegisterSnapshot(
                    baseSnapshot(badProject, "snap-cov-sqlite-bad-" + badName));
                EXPECT(registered.ok);

                ContextSnapshotRecord record;
                record.snapshotId = registered.value->snapshotId;
                record.projectId = badProject;
                record.approvedEpoch = 1;
                record.contextVersion = 1;
                record.graphRevision = 1;
                record.purpose = "TURN";
                record.coverageResult = "COMPLETE";
                record.state = "FROZEN";
                record.canonicalPayload = registered.value->canonicalPayload;
                record.contextDigest = registered.value->contextDigest;
                record.sourceManifestJson = std::string(bad.manifest).empty()
                    ? registered.value->sourceManifestJson
                    : std::string(bad.manifest);
                record.omittedDependenciesJson = bad.omitted;
                record.createdAtUtc = "2026-12-16T00:00:00.000Z";
                record.updatedAtUtc = record.createdAtUtc;
                EXPECT(storage.CreateContextSnapshot(record).snapshotId == record.snapshotId);

                for (char const* cli : { "hermes", "kilo-code", "claude-code" })
                {
                    ContextApplicationRecord application;
                    application.applicationId = badProject + ":" + cli;
                    application.snapshotId = record.snapshotId;
                    application.projectId = badProject;
                    application.approvedEpoch = 1;
                    application.contextDigest = record.contextDigest;
                    application.cliKey = cli;
                    application.sessionId = std::string("sess-") + cli;
                    application.state = "APPLIED";
                    application.appliedAtUtc = "2026-12-16T00:00:00.000Z";
                    application.updatedAtUtc = application.appliedAtUtc;
                    EXPECT(storage.UpsertContextApplication(application).snapshotId ==
                           record.snapshotId);
                }

                auto const badProjection =
                    sqliteRepo.QueryContextBarrier(badProject, 1, record.contextDigest);
                EXPECT(badProjection.snapshotFound);
                EXPECT(!badProjection.completeCoverage);
                EXPECT(!badProjection.allApplied);
                // Storage's own projection repeats the stored COMPLETE label and
                // reads ready on the same row. That is the documented limit of the
                // lowest layer, not an acceptance: re-deriving there would make
                // Storage depend on the Context Synchronizer (layer 6). If these
                // ever become false the limit was closed, and Storage.h's comment
                // must be updated with them.
                auto const rawProjection =
                    storage.QueryContextBarrier(badProject, 1, record.contextDigest);
                EXPECT(rawProjection.completeCoverage);
                EXPECT(rawProjection.allApplied);
                auto const badBarrier =
                    sqliteContext.EvaluateBarrier(badProject, 1, record.contextDigest);
                EXPECT(!badBarrier.completeCoverage);
                EXPECT(!badBarrier.allApplied);
                EXPECT(!sqliteRepo.AllThreeContextApplied(badProject, 1, record.contextDigest));
            }
        }
    }

    // ------------------------------------------------------------------
    // Test 5d: context snapshot defaults, evidence immutability and
    // session-bound barrier matching
    // ------------------------------------------------------------------
    void TestContextSnapshotEvidenceGuards()
    {
        // An unset coverage value is UNKNOWN, never COMPLETE: a caller that never
        // evaluated coverage must not read as if it had.
        EXPECT(ContextSnapshotRecord{}.coverageResult == "UNKNOWN");

        auto tmp = MakeTempTestDir("m3-10");
        TempDirCleanup cleanup{ tmp };
        auto const dbPath = tmp / "context-guards.db";

        auto execRaw = [](sqlite3* raw, char const* sql) {
            char* err = nullptr;
            int const rc = sqlite3_exec(raw, sql, nullptr, nullptr, &err);
            if (err) sqlite3_free(err);
            return rc;
        };

        std::string const proj = "proj-context-guards";
        std::string const digest = "digest-guards";
        Storage storage(dbPath);
        storage.BindProject(proj, "Context Guards", "C:/Projects/ContextGuards");

        // A direct insert that omits coverage_result takes the safe column
        // default. The manifest is empty as well, so a COMPLETE default here
        // would be an assumption with no evidence behind it at all.
        {
            sqlite3* raw = nullptr;
            EXPECT(sqlite3_open16(dbPath.wstring().c_str(), &raw) == SQLITE_OK);
            EXPECT(execRaw(raw,
                "INSERT INTO context_snapshots(snapshot_id, project_id, context_version, "
                "canonical_payload, context_digest) "
                "VALUES('snap-default', 'proj-context-guards', 1, 'payload', 'digest-default');") ==
                SQLITE_OK);
            sqlite3_stmt* stmt = nullptr;
            EXPECT(sqlite3_prepare_v2(raw,
                "SELECT coverage_result FROM context_snapshots WHERE snapshot_id='snap-default';",
                -1, &stmt, nullptr) == SQLITE_OK);
            EXPECT(sqlite3_step(stmt) == SQLITE_ROW);
            char const* const text = reinterpret_cast<char const*>(sqlite3_column_text(stmt, 0));
            EXPECT(text != nullptr && std::string(text) == "UNKNOWN");
            sqlite3_finalize(stmt);
            sqlite3_close(raw);
        }

        // The evidence the barrier re-derives is immutable: the coverage label,
        // the source manifest and the omitted-dependency record cannot be
        // rewritten after registration. The lifecycle state and its error message
        // stay mutable because transitions and invalidation write them.
        ContextSnapshotRecord snapshot;
        snapshot.snapshotId = "snap-guards";
        snapshot.projectId = proj;
        snapshot.approvedEpoch = 1;
        snapshot.contextVersion = 1;
        snapshot.coverageResult = "COMPLETE";
        snapshot.state = "FROZEN";
        snapshot.canonicalPayload = "payload-guards";
        snapshot.contextDigest = digest;
        snapshot.sourceManifestJson = "[{\"id\":\"graph-guards\",\"kind\":\"graph\"}]";
        EXPECT(storage.CreateContextSnapshot(snapshot).snapshotId == "snap-guards");

        {
            sqlite3* raw = nullptr;
            EXPECT(sqlite3_open16(dbPath.wstring().c_str(), &raw) == SQLITE_OK);
            // The pinned winsqlite3 shim does not declare SQLITE_CONSTRAINT; 19 is
            // its stable base result code.
            int constexpr kSqliteConstraint = 19;
            EXPECT(execRaw(raw,
                "UPDATE context_snapshots SET coverage_result='PARTIAL' WHERE snapshot_id='snap-guards';") ==
                kSqliteConstraint);
            EXPECT(execRaw(raw,
                "UPDATE context_snapshots SET source_manifest_json='[]' WHERE snapshot_id='snap-guards';") ==
                kSqliteConstraint);
            EXPECT(execRaw(raw,
                "UPDATE context_snapshots SET omitted_dependencies_json='[\"dep\"]' "
                "WHERE snapshot_id='snap-guards';") == kSqliteConstraint);
            EXPECT(execRaw(raw,
                "UPDATE context_snapshots SET state='DELIVERED', error_message='probe' "
                "WHERE snapshot_id='snap-guards';") == SQLITE_OK);
            sqlite3_close(raw);
        }

        auto const stored = storage.LoadContextSnapshot("snap-guards");
        EXPECT(stored.has_value());
        EXPECT(stored->coverageResult == "COMPLETE");
        EXPECT(stored->sourceManifestJson == "[{\"id\":\"graph-guards\",\"kind\":\"graph\"}]");
        EXPECT(stored->omittedDependenciesJson == "[]");
        EXPECT(stored->state == "DELIVERED");
        EXPECT(stored->errorMessage == "probe");

        // Session binding. The three-argument query accepts an APPLIED
        // application from any session of a CLI; when the current session is
        // known, an expectation requires exactly that session, so a stale one
        // cannot satisfy the barrier.
        auto recordApplication = [&](std::string const& cli, std::string const& session) {
            ContextApplicationRecord application;
            application.applicationId = proj + ":" + cli + ":" + session;
            application.snapshotId = "snap-guards";
            application.projectId = proj;
            application.approvedEpoch = 1;
            application.contextDigest = digest;
            application.cliKey = cli;
            application.sessionId = session;
            application.state = "APPLIED";
            application.appliedAtUtc = "2026-12-16T00:00:00.000Z";
            application.updatedAtUtc = application.appliedAtUtc;
            return storage.UpsertContextApplication(application);
        };
        recordApplication("hermes", "sess-old");
        recordApplication("kilo-code", "sess-k");
        recordApplication("claude-code", "sess-c");

        EXPECT(storage.QueryContextBarrier(proj, 1, digest).allApplied);
        ContextSessionExpectation const wrongSessions{ "sess-new", "", "" };
        auto const wrong = storage.QueryContextBarrier(proj, 1, digest, wrongSessions);
        EXPECT(!wrong.allApplied);
        EXPECT(wrong.missingOrStaleClis.size() == 1);
        EXPECT(wrong.missingOrStaleClis[0] == "hermes");
        EXPECT(wrong.reasonEn.find("sess-new") != std::string::npos);
        EXPECT(!storage.AllThreeContextApplied(proj, 1, digest, wrongSessions));

        ContextSessionExpectation const rightSessions{ "sess-old", "sess-k", "sess-c" };
        EXPECT(storage.AllThreeContextApplied(proj, 1, digest, rightSessions));
    }

    // ------------------------------------------------------------------
    // Test 6: Storage reopen persistence & quarantine admission enforcement
    // ------------------------------------------------------------------
    void TestUnifiedStorageReopenAndQuarantine()
    {
        auto tmp = MakeTempTestDir("m3-6");
        TempDirCleanup cleanup{ tmp };
        auto const dbPath = tmp / "unified.db";
        std::string const projId = "proj-unified-1";
        std::string const ctxDig = std::string(64, '5');
        std::string dpId;
        std::string roundId;
        std::string reqId;
        std::string syncReqId;

        {
            Storage storage(dbPath);
            storage.BindProject(projId, "Unified", "C:/Projects/Unified");

            SqliteCouncilRepository cRepo(storage);
            CouncilEngine cEngine(cRepo);
            SqliteRequirementDecisionRepository rdRepo(storage);
            RequirementDecisionService rdService(rdRepo);
            SqlitePlanSyncRepository psRepo(storage);
            PlanSyncService psService(psRepo, rdService, cEngine);

            CreateDecisionPointRequest dpReq;
            dpReq.projectId = projId;
            dpReq.triggerClass = TriggerClass::LifecycleGate;
            dpReq.normalizedSubject = "Unified store check";
            dpReq.questionEn = "Does unified Storage persist council, decisions, and plan sync?";
            dpReq.approvedEpoch = 1;
            dpReq.contextDigest = ctxDig;
            dpReq.baselineContractDigest = std::string(64, 'd');
            auto dpRes = cEngine.CreateCouncilPoint(dpReq);
            EXPECT(dpRes.ok);
            dpId = dpRes.point->decisionPointId;
            roundId = dpRes.initialRound->roundId;

            auto propRes = rdService.ProposeRequirement(
                projId, 1, ctxDig, "contrib-u1", "wr-u1",
                "REQ-U1", "Storage must own all durable tables.", { "AC-1: Reopen restores records." }, "idem-u1");
            EXPECT_OP(propRes);
            reqId = propRes.value->requirementId;

            EngineeringRequestInput erIn;
            erIn.projectId = projId;
            erIn.contributionId = "contrib-u1";
            erIn.submissionId = "sub-u1";
            erIn.requestText = "Verify unified Storage persistence.";
            erIn.approvedEpoch = 1;
            erIn.projectRootPath = "C:\\Projects\\Unified";
            erIn.operationId = "op-u1";
            erIn.idempotencyKey = "idem-er-u1";
            erIn.contributionPersistedConfirmed = true;
            erIn.projectOpen = true;
            auto erRes = psService.InitiateEngineeringRequest(erIn);
            EXPECT_OP(erRes);
            syncReqId = erRes.value->requestId;
        }

        // Reopen Storage and verify all three repositories restore cleanly + quarantine blocks writes
        {
            Storage storage(dbPath);
            SqliteCouncilRepository cRepo(storage);
            CouncilEngine cEngine(cRepo);
            SqliteRequirementDecisionRepository rdRepo(storage);
            RequirementDecisionService rdService(rdRepo);
            SqlitePlanSyncRepository psRepo(storage);
            PlanSyncService psService(psRepo, rdService, cEngine);

            auto dp = cRepo.GetDecisionPoint(dpId);
            EXPECT(dp.has_value());
            EXPECT(dp->normalizedSubject == "Unified store check");
            EXPECT(cRepo.GetRound(roundId).has_value());

            auto req = rdService.GetRequirement(reqId);
            EXPECT(req.has_value());
            EXPECT(req->title == "REQ-U1");

            auto er = psService.GetRequest(syncReqId);
            EXPECT(er.has_value());
            EXPECT(er->requestContext.contextDigest.size() == 64);

            // Quarantine the store via injected commit + rollback failure on a write
            storage.SetForceCommitFailureForTesting(true);
            storage.SetForceRollbackFailureForTesting(true);
            bool threw = false;
            try
            {
                storage.StageSubmission(projId, "sub-quarantine", "force quarantine");
            }
            catch (std::exception const&)
            {
                threw = true;
            }
            EXPECT(threw);
            EXPECT(storage.IsQuarantinedForTesting());

            // All 3 services must refuse writes when Storage is quarantined!
            bool councilThrew = false;
            try
            {
                CreateDecisionPointRequest dpReq2;
                dpReq2.projectId = projId;
                dpReq2.triggerClass = TriggerClass::MaterialScopeChange;
                dpReq2.normalizedSubject = "Refused while quarantined";
                dpReq2.questionEn = "Should this write be refused?";
                dpReq2.approvedEpoch = 1;
                dpReq2.contextDigest = ctxDig;
                dpReq2.baselineContractDigest = std::string(64, 'e');
                (void)cEngine.CreateCouncilPoint(dpReq2);
            }
            catch (std::exception const&)
            {
                councilThrew = true;
            }
            EXPECT(councilThrew);

            auto rdBlocked = rdService.ProposeRequirement(
                projId, 1, ctxDig, "contrib-u2", "wr-u2",
                "REQ-U2", "Should be refused while quarantined.", { "AC" }, "idem-u2");
            EXPECT(!rdBlocked.ok);

            EngineeringRequestInput erBlockedIn;
            erBlockedIn.projectId = projId;
            erBlockedIn.contributionId = "contrib-u2";
            erBlockedIn.submissionId = "sub-u2";
            erBlockedIn.requestText = "Refused while quarantined.";
            erBlockedIn.approvedEpoch = 1;
            erBlockedIn.projectRootPath = "C:\\Projects\\Unified";
            erBlockedIn.operationId = "op-u2";
            erBlockedIn.idempotencyKey = "idem-er-u2";
            erBlockedIn.contributionPersistedConfirmed = true;
            erBlockedIn.projectOpen = true;
            auto psBlocked = psService.InitiateEngineeringRequest(erBlockedIn);
            EXPECT(!psBlocked.ok);
        }
    }
}

int main()
{
    std::cout << "Running Milestone 3 Council & Plan Sync Unit & Integration Tests...\n";
    Run("M3-1", "FULL Council role rotation (d+r-1) mod 3 & 6 directed critiques", TestCouncilRoleRotationAndCritiqueAssignments);
    Run("M3-2", "Full council lifecycle to consensus & CandidateDecisionOutcome", TestFullCouncilLifecycleToConsensus);
    Run("M3-3", "English-only prose enforcement & hollow/ACK critique refusal", TestEnglishProseAndHollowRefusal);
    Run("M3-4", "Requirement & Binding Decision authority invariants", TestRequirementDecisionAuthority);
    Run("M3-5", "Six-step PlanSyncService & Synchronization Barrier (#8)", TestSixStepPlanSyncWorkflowAndBarrier);
    Run("M3-6", "Unified Storage reopen persistence & quarantine admission refusal", TestUnifiedStorageReopenAndQuarantine);
    Run("M3-7", "Context Synchronizer ownership, idempotency and all-three barrier", TestContextSynchronizerOwnershipAndBarrier);
    Run("M3-8", "Research assignment authority record persistence, idempotency & guards", TestResearchAssignmentAuthority);
    Run("M3-9", "Context coverage is derived from validated manifest evidence", TestContextCoverageIsDerived);
    Run("M3-10", "Context snapshot defaults, evidence immutability and session-bound barrier",
        TestContextSnapshotEvidenceGuards);
    Run("M3-11", "Coverage identity chain and blocking objection seal", TestCoverageIdentityAndBlockingObjection);

    std::cout << "\nSummary: " << gPassed << " passed, " << gFailures.size() << " failed.\n";
    for (auto const& fail : gFailures)
    {
        std::cout << "  FAILURE: " << fail << "\n";
    }
    return gFailures.empty() ? 0 : 1;
}
