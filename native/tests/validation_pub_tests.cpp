// Milestone 5 standalone test suite:
//   Layer 11: EvidenceEngine (provenance, SHA-256 bytes, citations, manifests)
//   Layer 10: ValidationRepairEngine (task-appropriate oracles, English-only gate,
//             conflict assessment, bounded hypothesis-driven repair)
//   Layer  8: PublicationJournal (baseline capture, concurrent user edit detection,
//             durable journaled publication, post-publication SHA-256 verification,
//             mid-publication crash recovery, DeliverySummary cards)

#include "../Mayasaba/EvidenceEngine.h"
#include "../Mayasaba/ValidationRepairEngine.h"
#include "../Mayasaba/PublicationJournal.h"
#include "../Mayasaba/RepositoryManifest.h"
#include "../Mayasaba/RuntimeSchemaValidator.h"
#include "../Mayasaba/CanonicalJson.h"
#include "../Mayasaba/NativeIds.h"
#include "../Mayasaba/Sha256Hex.h"

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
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

namespace
{
    namespace fs = std::filesystem;
    using namespace mayasaba;
    using namespace mayasaba::evidence;
    using namespace mayasaba::validation;
    using namespace mayasaba::publication;
    using namespace mayasaba::manifest;
    using namespace mayasaba::schema;

    int gPassed = 0;
    std::vector<std::string> gFailures;

    void Run(char const* id, char const* name, void (*fn)())
    {
        std::cout << "  [" << id << "] " << name << " ... " << std::flush;
        try
        {
            fn();
            ++gPassed;
            std::cout << "PASS\n";
        }
        catch (std::exception const& ex)
        {
            gFailures.push_back(std::string(id) + ": " + ex.what());
            std::cout << "FAIL: " << ex.what() << "\n";
        }
    }

    struct TempDirGuard
    {
        fs::path root;
        explicit TempDirGuard(std::string const& tag)
        {
            wchar_t tmp[MAX_PATH]{};
            DWORD n = GetTempPathW(MAX_PATH, tmp);
            EXPECT(n > 0 && n < MAX_PATH);
            root = fs::path(std::wstring(tmp, n)) / ("mayasaba_m5_" + tag + "_" + NewUuid());
            std::error_code ec;
            fs::create_directories(root, ec);
            EXPECT(!ec && fs::exists(root, ec));
        }
        ~TempDirGuard()
        {
            std::error_code ec;
            fs::remove_all(root, ec);
        }
    };

    void WriteTextFile(fs::path const& path, std::string_view content)
    {
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        EXPECT(f.is_open());
        f.write(content.data(), static_cast<std::streamsize>(content.size()));
        f.flush();
        EXPECT(!f.bad());
    }

    std::string ReadTextFile(fs::path const& path)
    {
        std::ifstream f(path, std::ios::binary);
        EXPECT(f.is_open());
        std::ostringstream ss;
        ss << f.rdbuf();
        return ss.str();
    }

    std::wstring CmdExePath()
    {
        wchar_t sys[MAX_PATH]{};
        UINT n = GetSystemDirectoryW(sys, static_cast<UINT>(std::size(sys)));
        EXPECT(n > 0 && n < std::size(sys));
        return std::wstring(sys, n) + L"\\cmd.exe";
    }

    // ------------------------------------------------------------------
    // Test (a): Document & Data tasks complete & publish WITHOUT a software build gate
    // ------------------------------------------------------------------
    void TestDocumentTaskWithoutBuildGate()
    {
        TempDirGuard sandbox("doc_nobuild");
        fs::path canonical = sandbox.root / "canonical";
        fs::path staged = sandbox.root / "staged";
        fs::path journals = sandbox.root / "journals";
        fs::create_directories(canonical);
        fs::create_directories(staged);
        fs::create_directories(journals);

        std::string const projId = NewUuid();
        std::string const taskId = NewUuid();
        std::string const attemptId = NewUuid();

        WriteTextFile(canonical / "report.md", "# Draft Report\n\nInitial version.\n");
        auto baseline = PublicationJournal::CaptureBaseline(projId, taskId, canonical, { "report.md" });
        EXPECT(baseline.files.size() == 1);
        EXPECT(baseline.files[0].existed);

        std::string const finalReport =
            "# Quarterly Engineering Summary\n\n"
            "## Overview\n\n"
            "The system completed validation with zero errors and verified all output files.\n\n"
            "## Findings\n\n"
            "All data records passed schema checks and English prose checks cleanly.\n";
        WriteTextFile(staged / "report.md", finalReport);

        CollectionRequest creq;
        creq.projectId = projId;
        creq.taskId = taskId;
        creq.attemptId = attemptId;
        creq.fencingVersion = 1;
        creq.workspaceRoot = staged;
        creq.relativePaths = { "report.md" };

        EvidenceManifest manifest = EvidenceEngine::CollectManifest(creq);
        EXPECT(manifest.allObserved());
        EXPECT(manifest.artifacts.size() == 1);
        EXPECT(manifest.manifestDigest.size() == 64);

        auto cit = EvidenceEngine::CreateLineCitation(
            staged, manifest.artifacts[0], 5, 5, "The system completed validation");
        EXPECT(cit.verified);

        std::vector<ValidationCriterion> criteria;

        ValidationCriterion docCrit;
        docCrit.criterionId = "CRIT-DOC-1";
        docCrit.requirementId = "REQ-1";
        docCrit.oracleClass = OracleClass::DocumentStructure;
        docCrit.applicableWorkKind = WorkKind::DocumentReport;
        docCrit.targetRelativePaths = { "report.md" };
        DocumentOracleSpec docSpec;
        docSpec.requireEnglishOnly = true;
        docSpec.requiredHeadings = { "# Quarterly Engineering Summary", "## Overview", "## Findings" };
        docSpec.minWordCount = 15;
        docCrit.documentSpec = docSpec;
        criteria.push_back(docCrit);

        // Even if an external template includes a BuildCompile criterion, DocumentReport
        // resolves it cleanly to NOT_APPLICABLE without invoking any build executable!
        ValidationCriterion nonApplicableBuild;
        nonApplicableBuild.criterionId = "CRIT-BUILD-IGN";
        nonApplicableBuild.requirementId = "REQ-OPT";
        nonApplicableBuild.oracleClass = OracleClass::BuildCompile;
        nonApplicableBuild.applicableWorkKind = WorkKind::SoftwareCode;
        criteria.push_back(nonApplicableBuild);

        AcceptanceEvidenceMatrix matrix = ValidationRepairEngine::EvaluateMatrix(
            projId, taskId, attemptId, WorkKind::DocumentReport, staged, manifest, criteria);

        for (auto const& r : matrix.results)
        {
            std::cout << "  DEBUG RES: crit=" << r.criterionId
                      << " state=" << ValidationStateText(r.state)
                      << " verdict=" << (int)r.verdict
                      << " blocking=" << r.blocking
                      << " reason=\"" << r.diagnosticEn << "\"\n";
        }
        std::cout << "  DEBUG MATRIX: hasConflict=" << matrix.conflicts.hasConflict
                  << " stale=" << matrix.stale
                  << " unresDis=" << matrix.unresolvedDisagreements.size()
                  << " allBlocking=" << matrix.allBlockingPassed() << "\n";

        EXPECT(matrix.allBlockingPassed());
        EXPECT(matrix.results.size() == 2);
        EXPECT(matrix.results[0].verdict == CriterionVerdict::Pass);
        EXPECT(matrix.results[1].verdict == CriterionVerdict::NotApplicable);
        EXPECT(!matrix.results[1].execution.has_value());

        PublicationRequest pubReq;
        pubReq.projectId = projId;
        pubReq.taskId = taskId;
        pubReq.attemptId = attemptId;
        pubReq.fencingVersion = 1;
        pubReq.canonicalRoot = canonical;
        pubReq.stagedRoot = staged;
        pubReq.journalRoot = journals;
        pubReq.baseline = baseline;
        pubReq.candidateRelativePaths = { "report.md" };
        pubReq.validationMatrix = matrix;

        PublicationResult pub = PublicationJournal::PublishWithJournal(pubReq);
        EXPECT(pub.published());
        EXPECT(pub.journal.state == JournalState::Published);
        EXPECT(ReadTextFile(canonical / "report.md") == finalReport);
        EXPECT(pub.deliverySummary.artifacts.size() == 1);
        EXPECT(pub.deliverySummary.artifacts[0].verifiedPostPublication);

        // Non-English document must fail closed under EnglishProseOnly
        WriteTextFile(staged / "french.md", "# Rapport\n\nBonjour tout le monde.\n");
        CollectionRequest frReq = creq;
        frReq.relativePaths = { "french.md" };
        EvidenceManifest frManifest = EvidenceEngine::CollectManifest(frReq);
        ValidationCriterion frCrit = docCrit;
        frCrit.criterionId = "CRIT-ENG-FAIL";
        frCrit.targetRelativePaths = { "french.md" };
        frCrit.documentSpec->requiredHeadings.clear();
        frCrit.documentSpec->minWordCount = 1;
        AcceptanceEvidenceMatrix frMatrix = ValidationRepairEngine::EvaluateMatrix(
            projId, taskId, attemptId, WorkKind::DocumentReport, staged, frManifest, { frCrit });
        EXPECT(!frMatrix.allBlockingPassed());
        EXPECT(frMatrix.results[0].verdict == CriterionVerdict::Fail);
        EXPECT(frMatrix.results[0].failureClass == FailureClass::EnglishPolicyViolation);

        // DataTransform task (JSON + CSV) also validates without software build gate
        WriteTextFile(staged / "metrics.json", "{\"count\":42,\"status\":\"ready\"}");
        WriteTextFile(staged / "rows.csv", "name,score\nalpha,10\nbeta,20\n");
        CollectionRequest dataReq = creq;
        dataReq.relativePaths = { "metrics.json", "rows.csv" };
        EvidenceManifest dataManifest = EvidenceEngine::CollectManifest(dataReq);

        ValidationCriterion jsonCrit;
        jsonCrit.criterionId = "CRIT-JSON";
        jsonCrit.oracleClass = OracleClass::DataSchemaIntegrity;
        jsonCrit.applicableWorkKind = WorkKind::DataTransform;
        jsonCrit.targetRelativePaths = { "metrics.json" };
        DataOracleSpec jsonSpec;
        jsonSpec.format = "JSON";
        jsonSpec.requireCanonicalJson = true;
        jsonSpec.requiredJsonKeys = { "count", "status" };
        jsonCrit.dataSpec = jsonSpec;

        ValidationCriterion csvCrit;
        csvCrit.criterionId = "CRIT-CSV";
        csvCrit.oracleClass = OracleClass::DataSchemaIntegrity;
        csvCrit.applicableWorkKind = WorkKind::DataTransform;
        csvCrit.targetRelativePaths = { "rows.csv" };
        DataOracleSpec csvSpec;
        csvSpec.format = "CSV";
        csvSpec.requiredCsvColumns = { "name", "score" };
        csvSpec.minDataRows = 2;
        csvSpec.requireEnglishHeaders = true;
        csvCrit.dataSpec = csvSpec;

        AcceptanceEvidenceMatrix dataMatrix = ValidationRepairEngine::EvaluateMatrix(
            projId, taskId, attemptId, WorkKind::DataTransform, staged, dataManifest, { jsonCrit, csvCrit });
        EXPECT(dataMatrix.allBlockingPassed());
    }

    // ------------------------------------------------------------------
    // Test (b): Software task bounded repair loop (succeeds & exhausts limit cleanly)
    // ------------------------------------------------------------------
    void TestSoftwareBoundedRepairLoop()
    {
        TempDirGuard sandbox("repair");
        fs::path staged = sandbox.root / "staged";
        fs::create_directories(staged);

        std::string const projId = NewUuid();
        std::string const taskId = NewUuid();
        std::string const attemptId = NewUuid();

        // A real Windows batch script acts as the build/test verification oracle via ExecutionKernel
        WriteTextFile(staged / "state.txt", "BROKEN_V0\n");
        WriteTextFile(staged / "run_check.cmd",
            "@echo off\r\n"
            "for /f \"usebackq delims=\" %%L in (\"state.txt\") do echo ST_%%L\r\n"
            "findstr /C:\"FIXED_OK\" state.txt >nul\r\n"
            "if errorlevel 1 (\r\n"
            "  exit /b 1\r\n"
            ")\r\n"
            "echo TEST_PASSED_OK\r\n"
            "exit /b 0\r\n");

        ValidationCriterion testCrit;
        testCrit.criterionId = "CRIT-SW-TEST";
        testCrit.requirementId = "REQ-SW-1";
        testCrit.oracleClass = OracleClass::UnitIntegrationTest;
        testCrit.applicableWorkKind = WorkKind::SoftwareCode;
        testCrit.targetRelativePaths = { "state.txt", "run_check.cmd" };
        CommandOracleSpec cmdSpec;
        cmdSpec.executablePath = CmdExePath();
        cmdSpec.arguments = L"/c .\\run_check.cmd";
        cmdSpec.expectedExitCode = 0;
        cmdSpec.requiredStdoutSubstring = "TEST_PASSED_OK";
        testCrit.commandSpec = cmdSpec;

        ValidationCriterion integrityCrit;
        integrityCrit.criterionId = "CRIT-SW-INT";
        integrityCrit.requirementId = "REQ-SW-2";
        integrityCrit.oracleClass = OracleClass::ArtifactIntegrity;
        integrityCrit.applicableWorkKind = WorkKind::SoftwareCode;
        integrityCrit.targetRelativePaths = { "state.txt" };

        CollectionRequest creq;
        creq.projectId = projId;
        creq.taskId = taskId;
        creq.attemptId = attemptId;
        creq.fencingVersion = 3;
        creq.workspaceRoot = staged;
        creq.relativePaths = { "state.txt", "run_check.cmd" };

        RepairPolicy policy;
        policy.maxRepairAttempts = 3;
        policy.stopOnRepeatedSignature = true;

        // Case 1: Fixes on attempt 2 and passes all checks + regressions
        RepairLoopResult okRes = ValidationRepairEngine::RunBoundedRepairLoop(
            creq,
            WorkKind::SoftwareCode,
            { testCrit, integrityCrit },
            policy,
            [](FailureDiagnostic const& diag, std::size_t attemptNum, std::vector<RepairAttemptRecord> const&)
            {
                EXPECT(diag.criterionId == "CRIT-SW-TEST");
                EXPECT(diag.failureClass == FailureClass::CodeOrTest);
                RepairProposalResult prop;
                prop.proposed = true;
                if (attemptNum == 1)
                {
                    prop.hypothesis.summaryEn = "Hypothesis 1: update state marker to intermediate value.";
                    prop.hypothesis.expectedEffectEn = "Verify whether partial token satisfies check.";
                    prop.hypothesis.targetRelativePaths = { "state.txt" };
                    prop.applyEdits = [](fs::path const& root, std::string&)
                    {
                        WriteTextFile(root / "state.txt", "PARTIAL_ATTEMPT_1\n");
                        return true;
                    };
                }
                else
                {
                    prop.hypothesis.summaryEn = "Hypothesis 2: write FIXED_OK token into state.txt.";
                    prop.hypothesis.expectedEffectEn = "run_check.cmd exits 0 with TEST_PASSED_OK.";
                    prop.hypothesis.targetRelativePaths = { "state.txt" };
                    prop.applyEdits = [](fs::path const& root, std::string&)
                    {
                        WriteTextFile(root / "state.txt", "FIXED_OK\n");
                        return true;
                    };
                }
                return prop;
            });

        std::cout << "  DEBUG M5-B: state=" << RepairStateText(okRes.finalState)
                  << " attempts=" << okRes.attemptsExecuted
                  << " reason=\"" << okRes.finalReasonEn << "\"\n";
        for (auto const& at : okRes.attempts)
        {
            std::cout << "    attempt " << at.attemptNumber << " state=" << RepairStateText(at.state)
                      << " summary=\"" << at.summaryEn << "\"\n";
        }
        EXPECT(okRes.succeeded());
        EXPECT(okRes.finalState == RepairState::Succeeded);
        EXPECT(okRes.attemptsExecuted == 2);
        EXPECT(okRes.finalMatrix.allBlockingPassed());

        // Case 2: Unresolved failure hits maxRepairAttempts = 3 cleanly with distinct hypotheses
        WriteTextFile(staged / "state.txt", "BROKEN_V0\n");
        WriteTextFile(staged / "run_check.cmd",
            "@echo off\r\n"
            "for /f \"usebackq delims=\" %%L in (\"state.txt\") do echo ERR_%%L\r\n"
            "exit /b 2\r\n");

        RepairLoopResult limitRes = ValidationRepairEngine::RunBoundedRepairLoop(
            creq,
            WorkKind::SoftwareCode,
            { testCrit },
            policy,
            [](FailureDiagnostic const&, std::size_t attemptNum, std::vector<RepairAttemptRecord> const&)
            {
                RepairProposalResult prop;
                prop.proposed = true;
                prop.hypothesis.summaryEn = "Distinct hypothesis #" + std::to_string(attemptNum);
                prop.hypothesis.expectedEffectEn = "Change state.txt to test hypothesis #" + std::to_string(attemptNum);
                prop.hypothesis.targetRelativePaths = { "state.txt" };
                prop.applyEdits = [attemptNum](fs::path const& root, std::string&)
                {
                    WriteTextFile(root / "state.txt", "STILL_FAILING_" + std::to_string(attemptNum) + "\n");
                    return true;
                };
                return prop;
            });

        EXPECT(!limitRes.succeeded());
        EXPECT(limitRes.finalState == RepairState::Blocked);
        EXPECT(limitRes.attemptsExecuted == 3);
        EXPECT(!limitRes.finalMatrix.allBlockingPassed());

        // Case 3: Repeated identical signature stops immediately after attempt 1
        WriteTextFile(staged / "state.txt", "UNCHANGED_FAIL\n");
        WriteTextFile(staged / "run_check.cmd",
            "@echo off\r\n"
            "echo CONSTANT_FAILURE\r\n"
            "exit /b 3\r\n");

        RepairLoopResult repeatRes = ValidationRepairEngine::RunBoundedRepairLoop(
            creq,
            WorkKind::SoftwareCode,
            { testCrit },
            policy,
            [](FailureDiagnostic const&, std::size_t attemptNum, std::vector<RepairAttemptRecord> const&)
            {
                RepairProposalResult prop;
                prop.proposed = true;
                prop.hypothesis.summaryEn = "Attempt " + std::to_string(attemptNum) + " no-op.";
                prop.hypothesis.expectedEffectEn = "Expect same error to trigger loop stop.";
                prop.applyEdits = [](fs::path const&, std::string&) { return true; };
                return prop;
            });
        EXPECT(repeatRes.finalState == RepairState::Blocked);
        EXPECT(repeatRes.attemptsExecuted == 1);

        // Case 4: Missing toolchain executable does NOT enter source repair loop
        ValidationCriterion missingToolCrit = testCrit;
        missingToolCrit.commandSpec->executablePath = (staged / "nonexistent_compiler.exe").wstring();
        RepairLoopResult toolRes = ValidationRepairEngine::RunBoundedRepairLoop(
            creq,
            WorkKind::SoftwareCode,
            { missingToolCrit },
            policy,
            [](FailureDiagnostic const&, std::size_t, std::vector<RepairAttemptRecord> const&) -> RepairProposalResult
            {
                throw std::runtime_error("Should not attempt source repair on missing toolchain");
            });
        EXPECT(toolRes.finalState == RepairState::Blocked);
        EXPECT(toolRes.attemptsExecuted == 0);
    }

    // ------------------------------------------------------------------
    // Test (c): Concurrent user edit in canonical root triggers ConflictDetected
    //           and preserves BOTH user file and staged candidate untouched
    // ------------------------------------------------------------------
    void TestConcurrentUserEditConflictPreservation()
    {
        TempDirGuard sandbox("conflict");
        fs::path canonical = sandbox.root / "canonical";
        fs::path staged = sandbox.root / "staged";
        fs::path journals = sandbox.root / "journals";
        fs::create_directories(canonical);
        fs::create_directories(staged);
        fs::create_directories(journals);

        std::string const projId = NewUuid();
        std::string const taskId = NewUuid();
        std::string const attemptId = NewUuid();

        WriteTextFile(canonical / "notes.md", "# Notes\n\nBaseline content.\n");
        auto baseline = PublicationJournal::CaptureBaseline(projId, taskId, canonical, { "notes.md", "new_by_user.md" });

        // Agent prepares validated candidate in staged root
        std::string const candidateContent = "# Notes\n\nCandidate content verified by validation.\n";
        WriteTextFile(staged / "notes.md", candidateContent);

        CollectionRequest creq;
        creq.projectId = projId;
        creq.taskId = taskId;
        creq.attemptId = attemptId;
        creq.fencingVersion = 2;
        creq.workspaceRoot = staged;
        creq.relativePaths = { "notes.md" };
        EvidenceManifest manifest = EvidenceEngine::CollectManifest(creq);

        ValidationCriterion crit;
        crit.criterionId = "CRIT-NOTES";
        crit.oracleClass = OracleClass::DocumentStructure;
        crit.applicableWorkKind = WorkKind::DocumentReport;
        crit.targetRelativePaths = { "notes.md" };
        DocumentOracleSpec docSpec;
        docSpec.requireEnglishOnly = true;
        docSpec.requiredHeadings = { "# Notes" };
        crit.documentSpec = docSpec;

        AcceptanceEvidenceMatrix matrix = ValidationRepairEngine::EvaluateMatrix(
            projId, taskId, attemptId, WorkKind::DocumentReport, staged, manifest, { crit });
        for (auto const& r : matrix.results)
        {
            std::cout << "  DEBUG M5-D RES: crit=" << r.criterionId
                      << " state=" << ValidationStateText(r.state)
                      << " verdict=" << (int)r.verdict
                      << " reason=\"" << r.diagnosticEn << "\"\n";
        }
        EXPECT(matrix.allBlockingPassed());

        // User concurrently edits notes.md in canonical root while agent worked!
        std::string const userEditContent = "# Notes\n\nUser wrote urgent manual edits here.\n";
        WriteTextFile(canonical / "notes.md", userEditContent);

        PublicationRequest pubReq;
        pubReq.projectId = projId;
        pubReq.taskId = taskId;
        pubReq.attemptId = attemptId;
        pubReq.fencingVersion = 2;
        pubReq.canonicalRoot = canonical;
        pubReq.stagedRoot = staged;
        pubReq.journalRoot = journals;
        pubReq.baseline = baseline;
        pubReq.candidateRelativePaths = { "notes.md" };
        pubReq.validationMatrix = matrix;

        PublicationResult pub = PublicationJournal::PublishWithJournal(pubReq);
        EXPECT(!pub.published());
        EXPECT(pub.disposition == PublicationDisposition::ConflictDetected);
        EXPECT(pub.journal.state == JournalState::ConflictDetected);
        EXPECT(pub.conflicts.size() == 1);
        EXPECT(pub.conflicts[0].relativePath == "notes.md");
        EXPECT(pub.conflicts[0].reason == ConflictReason::ContentHashMismatch);

        // Zero silent overwrite: BOTH user file and staged candidate preserved byte-for-byte!
        EXPECT(ReadTextFile(canonical / "notes.md") == userEditContent);
        EXPECT(ReadTextFile(staged / "notes.md") == candidateContent);
        EXPECT(pub.deliverySummary.disposition == PublicationDisposition::ConflictDetected);
        EXPECT(pub.deliverySummary.conflicts.size() == 1);
    }

    // ------------------------------------------------------------------
    // Test (d): Injected mid-publication interrupt triggers clean
    //           RecoverInterruptedPublication rollback & resume restoring exact bytes
    // ------------------------------------------------------------------
    void TestMidPublicationInterruptAndRecovery()
    {
        TempDirGuard sandbox("crash_recover");
        fs::path canonical = sandbox.root / "canonical";
        fs::path staged = sandbox.root / "staged";
        fs::path journals = sandbox.root / "journals";
        fs::create_directories(canonical);
        fs::create_directories(staged);
        fs::create_directories(journals);

        std::string const projId = NewUuid();
        std::string const taskId = NewUuid();
        std::string const attemptId = NewUuid();

        std::string const origA = "# File A\n\nOriginal A baseline bytes.\n";
        std::string const origB = "# File B\n\nOriginal B baseline bytes.\n";
        WriteTextFile(canonical / "a.md", origA);
        WriteTextFile(canonical / "b.md", origB);

        auto baseline = PublicationJournal::CaptureBaseline(projId, taskId, canonical, { "a.md", "b.md", "c.md" });

        std::string const candA = "# File A\n\nUpdated A candidate bytes.\n";
        std::string const candB = "# File B\n\nUpdated B candidate bytes.\n";
        std::string const candC = "# File C\n\nNewly added C candidate bytes.\n";
        WriteTextFile(staged / "a.md", candA);
        WriteTextFile(staged / "b.md", candB);
        WriteTextFile(staged / "c.md", candC);

        CollectionRequest creq;
        creq.projectId = projId;
        creq.taskId = taskId;
        creq.attemptId = attemptId;
        creq.fencingVersion = 5;
        creq.workspaceRoot = staged;
        creq.relativePaths = { "a.md", "b.md", "c.md" };
        EvidenceManifest manifest = EvidenceEngine::CollectManifest(creq);

        ValidationCriterion crit;
        crit.criterionId = "CRIT-MULTI-DOC";
        crit.oracleClass = OracleClass::DocumentStructure;
        crit.applicableWorkKind = WorkKind::DocumentReport;
        crit.targetRelativePaths = { "a.md", "b.md", "c.md" };
        DocumentOracleSpec docSpec;
        docSpec.requireEnglishOnly = true;
        crit.documentSpec = docSpec;

        AcceptanceEvidenceMatrix matrix = ValidationRepairEngine::EvaluateMatrix(
            projId, taskId, attemptId, WorkKind::DocumentReport, staged, manifest, { crit });
        for (auto const& r : matrix.results)
        {
            std::cout << "  DEBUG M5-D RES: crit=" << r.criterionId
                      << " state=" << ValidationStateText(r.state)
                      << " verdict=" << (int)r.verdict
                      << " reason=\"" << r.diagnosticEn << "\"\n";
        }
        EXPECT(matrix.allBlockingPassed());

        // Inject crash right after first file (a.md) is written in COMMITTING
        PublicationRequest pubReq;
        pubReq.publicationId = NewUuid();
        pubReq.projectId = projId;
        pubReq.taskId = taskId;
        pubReq.attemptId = attemptId;
        pubReq.fencingVersion = 5;
        pubReq.canonicalRoot = canonical;
        pubReq.stagedRoot = staged;
        pubReq.journalRoot = journals;
        pubReq.baseline = baseline;
        pubReq.candidateRelativePaths = { "a.md", "b.md", "c.md" };
        pubReq.validationMatrix = matrix;
        pubReq.faultInjection = FaultInjectionPoint::MidCommitAfterFirstFileWrite;

        PublicationResult crashed = PublicationJournal::PublishWithJournal(pubReq);
        EXPECT(crashed.disposition == PublicationDisposition::InterruptedUnknown);
        EXPECT(crashed.journal.state == JournalState::Committing);
        // Partial physical state on disk: a.md updated, b.md still original, c.md absent
        EXPECT(ReadTextFile(canonical / "a.md") == candA);
        EXPECT(ReadTextFile(canonical / "b.md") == origB);
        EXPECT(!fs::exists(canonical / "c.md"));

        // Recover with RollbackToBaseline -> restores exact baseline bytes for a.md & b.md
        PublicationResult rolledBack = PublicationJournal::RecoverInterruptedPublication(
            fs::path(crashed.journal.journalDirectory), RecoveryMode::RollbackToBaseline);
        EXPECT(rolledBack.disposition == PublicationDisposition::RolledBack);
        EXPECT(rolledBack.journal.state == JournalState::RolledBack);
        EXPECT(ReadTextFile(canonical / "a.md") == origA);
        EXPECT(ReadTextFile(canonical / "b.md") == origB);
        EXPECT(!fs::exists(canonical / "c.md"));

        // Second crash simulation: recover with ResumeOrRollback -> completes & verifies SHA-256!
        PublicationRequest pubReq2 = pubReq;
        pubReq2.publicationId = NewUuid();
        pubReq2.baseline = PublicationJournal::CaptureBaseline(projId, taskId, canonical, { "a.md", "b.md", "c.md" });
        PublicationResult crashed2 = PublicationJournal::PublishWithJournal(pubReq2);
        EXPECT(crashed2.disposition == PublicationDisposition::InterruptedUnknown);

        PublicationResult resumed = PublicationJournal::RecoverInterruptedPublication(
            fs::path(crashed2.journal.journalDirectory), RecoveryMode::ResumeOrRollback);
        EXPECT(resumed.published());
        EXPECT(resumed.journal.state == JournalState::Published);
        EXPECT(ReadTextFile(canonical / "a.md") == candA);
        EXPECT(ReadTextFile(canonical / "b.md") == candB);
        EXPECT(ReadTextFile(canonical / "c.md") == candC);
    }

    // ------------------------------------------------------------------
    // Test (e): Successful publication verifies post-publication SHA-256 bytes,
    //           emits concise DeliverySummary card, and EvidenceEngine checks integrity
    // ------------------------------------------------------------------
    void TestVerifiedPublicationAndDeliveryCard()
    {
        TempDirGuard sandbox("pub_verify");
        fs::path canonical = sandbox.root / "canonical";
        fs::path staged = sandbox.root / "staged";
        fs::path journals = sandbox.root / "journals";
        fs::create_directories(canonical);
        fs::create_directories(staged);
        fs::create_directories(journals);

        std::string const projId = NewUuid();
        std::string const taskId = NewUuid();
        std::string const attemptId = NewUuid();

        auto baseline = PublicationJournal::CaptureBaseline(projId, taskId, canonical, { "docs/summary.md", "data/output.json" });

        std::string const mdText = "# Release Notes\n\nAll tests passed and output files are verified.\n";
        std::string const jsonText = "{\"status\":\"verified\",\"total\":3}";
        WriteTextFile(staged / "docs/summary.md", mdText);
        WriteTextFile(staged / "data/output.json", jsonText);

        CollectionRequest creq;
        creq.projectId = projId;
        creq.taskId = taskId;
        creq.attemptId = attemptId;
        creq.fencingVersion = 7;
        creq.workspaceRoot = staged;
        // Include duplicate path intentionally to verify EvidenceEngine deduplication
        creq.relativePaths = { "docs/summary.md", "data/output.json", "docs/summary.md" };

        EvidenceManifest manifest = EvidenceEngine::CollectManifest(creq);
        EXPECT(manifest.artifacts.size() == 2);

        // Path traversal must be rejected
        std::string normOut, pathErr;
        EXPECT(!EvidenceEngine::ValidateRelativePath("../outside.txt", normOut, pathErr));

        ValidationCriterion mdCrit;
        mdCrit.criterionId = "CRIT-MD";
        mdCrit.oracleClass = OracleClass::DocumentStructure;
        mdCrit.applicableWorkKind = WorkKind::DocumentReport;
        mdCrit.targetRelativePaths = { "docs/summary.md" };
        mdCrit.documentSpec = DocumentOracleSpec{};

        ValidationCriterion jsCrit;
        jsCrit.criterionId = "CRIT-JSON";
        jsCrit.oracleClass = OracleClass::DataSchemaIntegrity;
        jsCrit.applicableWorkKind = WorkKind::DocumentReport;
        jsCrit.targetRelativePaths = { "data/output.json" };
        jsCrit.dataSpec = DataOracleSpec{ "JSON", true, { "status", "total" }, {}, 0, false };

        AcceptanceEvidenceMatrix matrix = ValidationRepairEngine::EvaluateMatrix(
            projId, taskId, attemptId, WorkKind::DocumentReport, staged, manifest, { mdCrit, jsCrit });
        EXPECT(matrix.allBlockingPassed());

        PublicationRequest pubReq;
        pubReq.projectId = projId;
        pubReq.taskId = taskId;
        pubReq.attemptId = attemptId;
        pubReq.fencingVersion = 7;
        pubReq.canonicalRoot = canonical;
        pubReq.stagedRoot = staged;
        pubReq.journalRoot = journals;
        pubReq.baseline = baseline;
        pubReq.candidateRelativePaths = { "docs/summary.md", "data/output.json" };
        pubReq.validationMatrix = matrix;

        PublicationResult pub = PublicationJournal::PublishWithJournal(pubReq);
        EXPECT(pub.published());
        EXPECT(pub.journal.state == JournalState::Published);
        EXPECT(pub.deliverySummary.disposition == PublicationDisposition::Published);
        EXPECT(pub.deliverySummary.artifacts.size() == 2);
        EXPECT(pub.deliverySummary.validationVerdicts.size() == 2);

        auto expectedMdSha = Sha256Hex(mdText);
        auto expectedJsonSha = Sha256Hex(jsonText);
        auto actualMdSha = Sha256HexFile(canonical / "docs/summary.md");
        auto actualJsonSha = Sha256HexFile(canonical / "data/output.json");
        EXPECT(expectedMdSha.has_value() && actualMdSha.has_value() && *expectedMdSha == *actualMdSha);
        EXPECT(expectedJsonSha.has_value() && actualJsonSha.has_value() && *expectedJsonSha == *actualJsonSha);

        for (auto const& item : pub.deliverySummary.artifacts)
        {
            EXPECT(item.verifiedPostPublication);
            if (item.relativePath == "docs/summary.md") EXPECT(item.sha256 == *expectedMdSha);
            if (item.relativePath == "data/output.json") EXPECT(item.sha256 == *expectedJsonSha);
        }

        // Verify detailsJson is canonical mayasaba-jcs-1 JSON
        auto canonCheck = canonical::Canonicalize(pub.deliverySummary.detailsJson);
        EXPECT(canonCheck.ok());
        EXPECT(canonCheck.bytes == pub.deliverySummary.detailsJson);

        // Verify EvidenceEngine::VerifyEvidenceBytes detects corruption on disk
        auto mdArt = manifest.findByRelativePath("docs/summary.md");
        EXPECT(mdArt.has_value());
        EXPECT(EvidenceEngine::VerifyEvidenceBytes(*mdArt, canonical / "docs/summary.md").ok());
        WriteTextFile(canonical / "docs/summary.md", mdText + "TAMPERED\n");
        auto corruptCheck = EvidenceEngine::VerifyEvidenceBytes(*mdArt, canonical / "docs/summary.md");
        EXPECT(!corruptCheck.ok());
        EXPECT(corruptCheck.status == VerificationStatus::SizeMismatch ||
               corruptCheck.status == VerificationStatus::DigestMismatch);
    }

    // ------------------------------------------------------------------
    // Test (f): UXE-03 capture happens at the authorized publication
    //           boundary, before staging cleanup, with exact bytes
    // ------------------------------------------------------------------
    void TestDiffCaptureBeforeStagingCleanup()
    {
        TempDirGuard sandbox("diff_capture");
        fs::path canonical = sandbox.root / "canonical";
        fs::path staged = sandbox.root / "staged";
        fs::path journals = sandbox.root / "journals";
        fs::create_directories(canonical);
        fs::create_directories(staged);
        fs::create_directories(journals);

        std::string const projId = NewUuid();
        std::string const taskId = NewUuid();
        std::string const attemptId = NewUuid();

        std::string const baselineText = "The summary is ready.\nIt has two lines.\n";
        std::string const proposedText = "The summary is ready.\nIt has two lines.\nA third line was added.\n";
        WriteTextFile(canonical / "sample.txt", baselineText);
        auto baseline = PublicationJournal::CaptureBaseline(projId, taskId, canonical, { "sample.txt" });
        WriteTextFile(staged / "sample.txt", proposedText);

        CollectionRequest creq;
        creq.projectId = projId;
        creq.taskId = taskId;
        creq.attemptId = attemptId;
        creq.fencingVersion = 1;
        creq.workspaceRoot = staged;
        creq.relativePaths = { "sample.txt" };
        EvidenceManifest manifest = EvidenceEngine::CollectManifest(creq);

        ValidationCriterion crit;
        crit.criterionId = "CRIT-CAPTURE";
        crit.oracleClass = OracleClass::DocumentStructure;
        crit.applicableWorkKind = WorkKind::DocumentReport;
        crit.targetRelativePaths = { "sample.txt" };
        DocumentOracleSpec docSpec;
        docSpec.requireEnglishOnly = true;
        crit.documentSpec = docSpec;

        AcceptanceEvidenceMatrix matrix = ValidationRepairEngine::EvaluateMatrix(
            projId, taskId, attemptId, WorkKind::DocumentReport, staged, manifest, { crit });
        EXPECT(matrix.allBlockingPassed());

        std::string capturedBaseline;
        std::string capturedProposed;
        bool stagingExistedAtCapture = false;
        bool canonicalUnchangedAtCapture = false;
        int hookCalls = 0;

        PublicationRequest pubReq;
        pubReq.projectId = projId;
        pubReq.taskId = taskId;
        pubReq.attemptId = attemptId;
        pubReq.fencingVersion = 1;
        pubReq.canonicalRoot = canonical;
        pubReq.stagedRoot = staged;
        pubReq.journalRoot = journals;
        pubReq.baseline = baseline;
        pubReq.candidateRelativePaths = { "sample.txt" };
        pubReq.validationMatrix = matrix;
        pubReq.diffCapture = [&](DiffCaptureBoundary const& boundary) -> std::string
        {
            ++hookCalls;
            // The staging tree has not been cleaned up yet, and the canonical
            // baseline has not been overwritten yet.
            stagingExistedAtCapture = fs::exists(staged / "sample.txt");
            canonicalUnchangedAtCapture = ReadTextFile(canonical / "sample.txt") == baselineText;
            EXPECT(boundary.files.size() == 1);
            EXPECT(boundary.files[0].relativePath == "sample.txt");
            if (boundary.files[0].baselineBytes) capturedBaseline = *boundary.files[0].baselineBytes;
            if (boundary.files[0].proposedBytes) capturedProposed = *boundary.files[0].proposedBytes;
            return {};
        };

        PublicationResult pub = PublicationJournal::PublishWithJournal(pubReq);
        EXPECT(pub.published());
        EXPECT(pub.diffCaptureDiagnosticEn.empty());
        EXPECT(hookCalls == 1);
        EXPECT(stagingExistedAtCapture);
        EXPECT(canonicalUnchangedAtCapture);
        EXPECT(capturedBaseline == baselineText);
        EXPECT(capturedProposed == proposedText);

        // Staging cleanup happens afterwards; the captured bytes do not depend
        // on it and are not re-read from the workspace.
        fs::remove_all(staged);
        EXPECT(!fs::exists(staged));
        EXPECT(capturedBaseline == baselineText);
        EXPECT(capturedProposed == proposedText);

        // A hook that reports a refusal is recorded and never changes the
        // publication decision.
        WriteTextFile(staged / "sample.txt", proposedText);
        PublicationRequest second = pubReq;
        second.publicationId = NewUuid();
        second.baseline = PublicationJournal::CaptureBaseline(projId, taskId, canonical, { "sample.txt" });
        second.diffCapture = [](DiffCaptureBoundary const&) -> std::string
        {
            return "Capture was intentionally skipped by the test.";
        };
        PublicationResult refusedHook = PublicationJournal::PublishWithJournal(second);
        EXPECT(refusedHook.published());
        EXPECT(refusedHook.diffCaptureDiagnosticEn == "Capture was intentionally skipped by the test.");
    }

    // ------------------------------------------------------------------
    // CB-12: Bounded, deterministic, reparse-safe RepositoryManifest
    // ------------------------------------------------------------------
    void TestRepositoryManifestBoundedAndReparseSafe()
    {
        TempDirGuard sandbox("cb12_manifest");
        fs::path repo = sandbox.root / "repo";
        fs::create_directories(repo / "src");
        fs::create_directories(repo / ".git" / "objects");
        fs::create_directories(repo / "obj" / "x64");
        fs::create_directories(repo / "bin" / "Release");
        fs::create_directories(repo / ".vs" / "cache");
        fs::create_directories(repo / "node_modules" / "pkg");

        WriteTextFile(repo / "README.md", "# Mayasaba Test Repo\n");
        WriteTextFile(repo / "src" / "main.cpp", "int main() { return 0; }\n");
        WriteTextFile(repo / ".git" / "HEAD", "ref: refs/heads/main\n");
        WriteTextFile(repo / "obj" / "x64" / "temp.obj", "OBJDATA");
        WriteTextFile(repo / "bin" / "Release" / "app.exe", "EXEDATA");
        WriteTextFile(repo / ".vs" / "cache" / "state.bin", "VSDATA");
        WriteTextFile(repo / "node_modules" / "pkg" / "index.js", "module.exports = {};");

        std::string const projId = NewUuid();
        RepositoryManifest m1 = RepositoryManifestBuilder::Build(projId, 1, repo);
        RepositoryManifest m2 = RepositoryManifestBuilder::Build(projId, 1, repo);

        EXPECT(m1.rootValid);
        EXPECT(m1.coverageStatus == ManifestCoverageStatus::Complete);
        EXPECT(m1.entries.size() == 2);
        EXPECT(m1.entries[0].relativePath == "README.md");
        EXPECT(m1.entries[1].relativePath == "src/main.cpp");
        EXPECT(m1.entries[0].coverageState == FileCoverageState::ContentInspected);
        EXPECT(m1.entries[0].sha256.size() == 64);
        EXPECT(!m1.entries[0].fileIdentity.empty());
        EXPECT(m1.excludedDirectories.size() == 5);

        // Deterministic canonical JSON & digest across repeated builds and all 3 CLIs
        EXPECT(m1.manifestDigest.size() == 64);
        EXPECT(m1.manifestJson == m2.manifestJson);
        EXPECT(m1.manifestDigest == m2.manifestDigest);

        auto assignments = RepositoryManifestBuilder::FreezeAllThreeAssignments(m1);
        EXPECT(assignments.size() == 3);
        EXPECT(assignments[0].cliKey == "hermes");
        EXPECT(assignments[1].cliKey == "kilo-code");
        EXPECT(assignments[2].cliKey == "claude-code");
        EXPECT(assignments[0].manifestDigest == m1.manifestDigest);
        EXPECT(assignments[1].manifestDigest == m1.manifestDigest);
        EXPECT(assignments[2].manifestDigest == m1.manifestDigest);

        // Controller-recomputed coverage rejects tampered digest
        RepositoryManifest tampered = m1;
        tampered.manifestDigest[0] = (tampered.manifestDigest[0] == 'a') ? 'b' : 'a';
        std::string recomputeReason;
        EXPECT(RepositoryManifestBuilder::RecomputeCoverage(tampered, recomputeReason) == ManifestCoverageStatus::Blocked);

        // Bounded truncation (maxFiles = 1)
        ManifestLimits tight;
        tight.maxFiles = 1;
        RepositoryManifest trunc = RepositoryManifestBuilder::Build(projId, 1, repo, tight);
        EXPECT(trunc.truncated);
        EXPECT(trunc.coverageStatus == ManifestCoverageStatus::BoundedTruncated);
        EXPECT(trunc.entries.size() == 1);

        // NTFS junction / reparse point exclusion
        fs::path outsideTarget = sandbox.root / "outside_secret";
        fs::create_directories(outsideTarget);
        WriteTextFile(outsideTarget / "secret.txt", "TOP_SECRET_OUTSIDE");
        fs::path junctionPath = repo / "linked_outside";

        std::string cmdArgs = "cmd.exe /c mklink /J \"" + PathToUtf8(junctionPath) + "\" \"" + PathToUtf8(outsideTarget) + "\"";
        std::wstring wCmd(cmdArgs.begin(), cmdArgs.end());
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        BOOL created = CreateProcessW(
            CmdExePath().c_str(), wCmd.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, repo.c_str(), &si, &pi);
        EXPECT(created == TRUE);
        WaitForSingleObject(pi.hProcess, 10000);
        DWORD mkExit = 1;
        GetExitCodeProcess(pi.hProcess, &mkExit);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        EXPECT(mkExit == 0);

        RepositoryManifest rep = RepositoryManifestBuilder::Build(projId, 1, repo);
        EXPECT(rep.reparsePointsRejected >= 1);
        EXPECT(rep.coverageStatus == ManifestCoverageStatus::Blocked);
        for (auto const& e : rep.entries)
        {
            EXPECT(e.relativePath.find("secret.txt") == std::string::npos);
        }
    }

    // ------------------------------------------------------------------
    // CB-14: Closed-shape runtime JSON schema conformance (5 v1 schemas)
    // ------------------------------------------------------------------
    void TestRuntimeSchemaConformanceAllFiveSchemas()
    {
        std::string const u1 = "11111111-1111-4111-8111-111111111111";
        std::string const u2 = "22222222-2222-4222-8222-222222222222";
        std::string const u3 = "33333333-3333-4333-8333-333333333333";
        std::string const u4 = "44444444-4444-4444-8444-444444444444";
        std::string const h1(64, 'a');
        std::string const ts = "2026-12-16T20:00:00.000Z";

        // 1. CommandEnvelope
        std::string const validCmd =
            "{\"contract_version\":\"1.0.0\",\"command_id\":\"" + u1 + "\","
            "\"command_type\":\"BindProjectRoot\",\"owner\":\"PROJECT_SERVICE\","
            "\"operation\":{\"operation_id\":\"" + u2 + "\",\"idempotency_key\":\"op-bind-project-0001\","
            "\"project_id\":\"" + u3 + "\",\"approved_epoch\":\"0\",\"issued_at_utc\":\"" + ts + "\","
            "\"active_deadline_ms\":\"30000\"},"
            "\"expected_record_version\":\"0\","
            "\"authority\":[{\"authority_type\":\"USER_ACTION\",\"authority_id\":\"" + u4 + "\","
            "\"authority_revision\":\"1\",\"scope_digest\":\"" + h1 + "\"}],"
            "\"payload\":{\"root\":\"C:/proj\"},\"payload_digest\":\"" + h1 + "\"}";
        EXPECT(RuntimeSchemaValidator::ValidateCommandEnvelope(validCmd).ok());

        // 2. WorkRequest
        std::string const validWr =
            "{\"contract_version\":\"1.0.0\",\"work_request_id\":\"" + u1 + "\","
            "\"project_id\":\"" + u2 + "\",\"contribution_id\":\"" + u3 + "\","
            "\"operation_id\":\"" + u4 + "\",\"idempotency_key\":\"wr-req-idemp-00001\","
            "\"approved_epoch\":\"1\",\"context_digest\":\"" + h1 + "\","
            "\"normalized_scope\":\"Implement bounded manifest\",\"requirement_ids\":[\"" + u1 + "\"],"
            "\"decision_ids\":[],\"status\":\"AUTHORIZED\",\"created_at_utc\":\"" + ts + "\"}";
        EXPECT(RuntimeSchemaValidator::ValidateWorkRequest(validWr).ok());

        // 3. TaskContract
        std::string const validTc =
            "{\"contract_version\":\"1.0.0\",\"task_id\":\"" + u1 + "\","
            "\"project_id\":\"" + u2 + "\",\"work_request_id\":\"" + u3 + "\","
            "\"approved_epoch\":\"1\",\"graph_revision\":\"1\",\"snapshot_digest\":\"" + h1 + "\","
            "\"assigned_cli\":\"HERMES_AGENT\",\"objective_en\":\"Build manifest module\","
            "\"allowed_read_paths\":[\"src/\"],\"allowed_write_paths\":[\"src/m.cpp\"],"
            "\"forbidden_paths\":[\".git/\"],\"criterion_ids\":[\"CRIT-1\"],"
            "\"contract_digest\":\"" + h1 + "\"}";
        EXPECT(RuntimeSchemaValidator::ValidateTaskContract(validTc).ok());

        // 4. ValidationVerdict
        std::string const validVv =
            "{\"contract_version\":\"1.0.0\",\"matrix_id\":\"" + u1 + "\","
            "\"project_id\":\"" + u2 + "\",\"task_id\":\"" + u3 + "\",\"attempt_id\":\"" + u4 + "\","
            "\"work_kind\":\"SOFTWARE_CODE\",\"criterion_id\":\"CRIT-1\","
            "\"oracle_class\":\"UNIT_INTEGRATION_TEST\",\"verdict\":\"PASS\",\"blocking\":true,"
            "\"manifest_digest\":\"" + h1 + "\",\"failure_class\":\"NONE\",\"observed_at_utc\":\"" + ts + "\"}";
        EXPECT(RuntimeSchemaValidator::ValidateValidationVerdict(validVv).ok());

        // 5. DeliverySummary
        std::string const validDs =
            "{\"contract_version\":\"1.0.0\",\"summary_id\":\"" + u1 + "\","
            "\"publication_id\":\"" + u2 + "\",\"project_id\":\"" + u3 + "\",\"task_id\":\"" + u4 + "\","
            "\"attempt_id\":\"" + u1 + "\",\"disposition\":\"PUBLISHED\","
            "\"card_title_en\":\"Published 1 file\",\"summary_en\":\"Verified post-publication SHA-256.\","
            "\"artifacts\":[{\"relative_path\":\"src/m.cpp\",\"sha256\":\"" + h1 + "\","
            "\"byte_size\":\"128\",\"verified_post_publication\":true}],"
            "\"validation_verdicts\":[{\"criterion_id\":\"CRIT-1\",\"oracle_class\":\"UNIT_INTEGRATION_TEST\","
            "\"verdict\":\"PASS\",\"blocking\":true,\"diagnostic_en\":\"All tests passed.\"}],"
            "\"published_at_utc\":\"" + ts + "\"}";
        EXPECT(RuntimeSchemaValidator::ValidateDeliverySummary(validDs).ok());

        // Negative cases:
        // (a) Missing required field
        std::string missingField =
            "{\"contract_version\":\"1.0.0\",\"work_request_id\":\"" + u1 + "\"}";
        auto rMissing = RuntimeSchemaValidator::ValidateWorkRequest(missingField);
        EXPECT(!rMissing.ok() && rMissing.errorCode == "SCHEMA_INVALID");

        // (b) Unknown extra key (closed schema)
        std::string extraKey = validWr;
        extraKey.pop_back();
        extraKey += ",\"unexpected_extra\":123}";
        auto rExtra = RuntimeSchemaValidator::ValidateWorkRequest(extraKey);
        EXPECT(!rExtra.ok() && rExtra.errorCode == "SCHEMA_INVALID");

        // (c) Invalid enum value
        std::string badEnum = validVv;
        auto pos = badEnum.find("\"PASS\"");
        EXPECT(pos != std::string::npos);
        badEnum.replace(pos, 6, "\"MAYBE\"");
        auto rEnum = RuntimeSchemaValidator::ValidateValidationVerdict(badEnum);
        EXPECT(!rEnum.ok() && rEnum.errorCode == "SCHEMA_INVALID");

        // (d) Invalid hex SHA-256 length
        std::string badSha = validTc;
        auto shaPos = badSha.find(h1);
        EXPECT(shaPos != std::string::npos);
        badSha.replace(shaPos, 64, "deadbeef");
        auto rSha = RuntimeSchemaValidator::ValidateTaskContract(badSha);
        EXPECT(!rSha.ok() && rSha.errorCode == "SCHEMA_INVALID");

        // (e) Invalid UTC calendar date (Feb 31)
        std::string badTs = validDs;
        auto tsPos = badTs.find(ts);
        EXPECT(tsPos != std::string::npos);
        badTs.replace(tsPos, ts.size(), "2026-02-31T20:00:00.000Z");
        auto rTs = RuntimeSchemaValidator::ValidateDeliverySummary(badTs);
        EXPECT(!rTs.ok() && rTs.errorCode == "SCHEMA_INVALID");

        // (f) Out-of-range integer (graph_revision == 0, min is 1)
        std::string badInt = validTc;
        auto grPos = badInt.find("\"graph_revision\":\"1\"");
        EXPECT(grPos != std::string::npos);
        badInt.replace(grPos, 20, "\"graph_revision\":\"0\"");
        auto rInt = RuntimeSchemaValidator::ValidateTaskContract(badInt);
        EXPECT(!rInt.ok() && rInt.errorCode == "SCHEMA_INVALID");

        // (g) Unsupported contract_version
        std::string badVer = validCmd;
        auto verPos = badVer.find("\"1.0.0\"");
        EXPECT(verPos != std::string::npos);
        badVer.replace(verPos, 7, "\"2.0.0\"");
        auto rVer = RuntimeSchemaValidator::ValidateCommandEnvelope(badVer);
        EXPECT(!rVer.ok() && rVer.errorCode == "CONTRACT_VERSION_UNSUPPORTED");
    }

    // ------------------------------------------------------------------
    // CB-05: Bounded repair driver stops on 3rd identical signature & reruns regressions
    // ------------------------------------------------------------------
    void TestRepairLoopThirdIdenticalSignatureAndRegression()
    {
        TempDirGuard sandbox("cb05_repair");
        fs::path staged = sandbox.root / "staged";
        fs::create_directories(staged);

        WriteTextFile(staged / "app.txt", "BROKEN\n");
        WriteTextFile(staged / "reg.txt", "REGRESSION_OK\n");
        WriteTextFile(staged / "check_app.cmd",
            "@echo off\r\n"
            "findstr /C:\"FIXED\" app.txt >nul\r\n"
            "if errorlevel 1 exit /b 1\r\n"
            "exit /b 0\r\n");
        WriteTextFile(staged / "check_reg.cmd",
            "@echo off\r\n"
            "findstr /C:\"REGRESSION_OK\" reg.txt >nul\r\n"
            "if errorlevel 1 exit /b 9\r\n"
            "exit /b 0\r\n");

        ValidationCriterion appCrit;
        appCrit.criterionId = "CRIT-APP";
        appCrit.oracleClass = OracleClass::UnitIntegrationTest;
        appCrit.applicableWorkKind = WorkKind::SoftwareCode;
        appCrit.targetRelativePaths = { "app.txt", "check_app.cmd" };
        CommandOracleSpec appCmd;
        appCmd.executablePath = CmdExePath();
        appCmd.arguments = L"/c .\\check_app.cmd";
        appCmd.expectedExitCode = 0;
        appCrit.commandSpec = appCmd;

        ValidationCriterion regCrit;
        regCrit.criterionId = "CRIT-REG";
        regCrit.oracleClass = OracleClass::UnitIntegrationTest;
        regCrit.applicableWorkKind = WorkKind::SoftwareCode;
        regCrit.targetRelativePaths = { "reg.txt", "check_reg.cmd" };
        CommandOracleSpec regCmd;
        regCmd.executablePath = CmdExePath();
        regCmd.arguments = L"/c .\\check_reg.cmd";
        regCmd.expectedExitCode = 0;
        regCrit.commandSpec = regCmd;

        CollectionRequest creq;
        creq.projectId = NewUuid();
        creq.taskId = NewUuid();
        creq.attemptId = NewUuid();
        creq.fencingVersion = 1;
        creq.workspaceRoot = staged;
        creq.relativePaths = { "app.txt", "reg.txt", "check_app.cmd", "check_reg.cmd" };

        // Case 1: Stop on 3rd identical failure signature with attempt persistence
        RepairPolicy cb05Policy;
        cb05Policy.maxRepairAttempts = 5;
        cb05Policy.stopOnRepeatedSignature = true;
        cb05Policy.maxIdenticalSignatures = 3;

        std::vector<RepairAttemptRecord> persistedRecords;
        RepairLoopResult res3 = ValidationRepairEngine::RunBoundedRepairLoop(
            creq,
            WorkKind::SoftwareCode,
            { appCrit, regCrit },
            cb05Policy,
            [](FailureDiagnostic const&, std::size_t attemptNum, std::vector<RepairAttemptRecord> const&)
            {
                RepairProposalResult prop;
                prop.proposed = true;
                prop.hypothesis.summaryEn = "Distinct no-op hypothesis #" + std::to_string(attemptNum);
                prop.hypothesis.expectedEffectEn = "Verify 3rd identical signature halt.";
                prop.applyEdits = [](fs::path const&, std::string&) { return true; };
                return prop;
            },
            {},
            [&](RepairAttemptRecord const& rec, std::string&)
            {
                persistedRecords.push_back(rec);
                return true;
            });

        EXPECT(res3.finalState == RepairState::Blocked);
        EXPECT(res3.attemptsExecuted == 3);
        EXPECT(persistedRecords.size() == 3);
        EXPECT(res3.attempts[0].persisted && res3.attempts[0].sameSignatureAttemptCount == 1);
        EXPECT(res3.attempts[1].persisted && res3.attempts[1].sameSignatureAttemptCount == 2);
        EXPECT(res3.attempts[2].persisted && res3.attempts[2].sameSignatureAttemptCount == 3);

        // Case 2: Repair fixes CRIT-APP but breaks regression check CRIT-REG -> caught by rerun
        RepairPolicy regPolicy;
        regPolicy.maxRepairAttempts = 2;
        regPolicy.stopOnRepeatedSignature = true;
        regPolicy.maxIdenticalSignatures = 3;

        RepairLoopResult regRes = ValidationRepairEngine::RunBoundedRepairLoop(
            creq,
            WorkKind::SoftwareCode,
            { appCrit, regCrit },
            regPolicy,
            [](FailureDiagnostic const&, std::size_t attemptNum, std::vector<RepairAttemptRecord> const&)
            {
                RepairProposalResult prop;
                prop.proposed = true;
                if (attemptNum == 1)
                {
                    prop.hypothesis.summaryEn = "Fix app.txt (accidentally breaks reg.txt)";
                    prop.hypothesis.expectedEffectEn = "CRIT-APP passes.";
                    prop.applyEdits = [](fs::path const& root, std::string&)
                    {
                        WriteTextFile(root / "app.txt", "FIXED\n");
                        WriteTextFile(root / "reg.txt", "REGRESSION_BROKEN\n");
                        return true;
                    };
                }
                else
                {
                    prop.hypothesis.summaryEn = "Restore reg.txt while keeping app.txt fixed";
                    prop.hypothesis.expectedEffectEn = "Both CRIT-APP and CRIT-REG pass.";
                    prop.applyEdits = [](fs::path const& root, std::string&)
                    {
                        WriteTextFile(root / "reg.txt", "REGRESSION_OK\n");
                        return true;
                    };
                }
                return prop;
            });

        EXPECT(regRes.succeeded());
        EXPECT(regRes.attemptsExecuted == 2);
        EXPECT(regRes.attempts[0].state == RepairState::Failed);
        EXPECT(regRes.attempts[1].state == RepairState::Succeeded);
    }
}

int main()
{
    std::cout << "Running Milestone 5 Validation, Repair, Evidence & Publication Tests...\n";
    Run("M5-A", "Document & Data tasks complete and publish without software build gate", TestDocumentTaskWithoutBuildGate);
    Run("M5-B", "Software task bounded repair loop succeeds and halts cleanly on budget/signature", TestSoftwareBoundedRepairLoop);
    Run("M5-C", "Concurrent user edit triggers ConflictDetected and preserves both files", TestConcurrentUserEditConflictPreservation);
    Run("M5-D", "Injected mid-publication interrupt recovers cleanly via rollback and resume", TestMidPublicationInterruptAndRecovery);
    Run("M5-E", "Successful publication verifies post-publication SHA-256 bytes and emits DeliverySummary", TestVerifiedPublicationAndDeliveryCard);
    Run("M5-F", "Diff capture happens at the publication boundary before staging cleanup", TestDiffCaptureBeforeStagingCleanup);
    Run("CB-12", "RepositoryManifest builds bounded, deterministic, reparse-safe manifests", TestRepositoryManifestBoundedAndReparseSafe);
    Run("CB-14", "RuntimeSchemaValidator enforces closed-shape v1 schema conformance", TestRuntimeSchemaConformanceAllFiveSchemas);
    Run("CB-05", "Bounded repair driver stops on 3rd identical signature and reruns regressions", TestRepairLoopThirdIdenticalSignatureAndRegression);

    std::cout << "\nSummary: " << gPassed << " passed, " << gFailures.size() << " failed.\n";
    for (auto const& fail : gFailures)
    {
        std::cout << "  FAILURE: " << fail << "\n";
    }
    return gFailures.empty() ? 0 : 1;
}
