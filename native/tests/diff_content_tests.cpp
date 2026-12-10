// UXE-03 durable diff-content layer tests.
//
// Exercises the Storage metadata authority and the DiffContentStore owner
// against a real SQLite store and real managed files:
//   capture, within-project dedup, hash verification on read, integrity
//   failure, the three policy modes, size limits, sensitive exclusion,
//   binary exclusion, project isolation, protection under storage pressure,
//   idempotent re-capture, crash recovery of a pending capture, historical
//   migration, exact-hash fallback and cross-project reference ownership.

#include "../Mayasaba/Storage.h"
#include "../Mayasaba/DiffContentStore.h"
#include "../Mayasaba/NativeIds.h"
#include "../Mayasaba/Sha256Hex.h"

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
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
    using namespace mayasaba::diffcontent;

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
            root = fs::path(std::wstring(tmp, n)) / ("mayasaba_diff_" + tag + "_" + NewUuid());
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

    fs::path Utf8ToPath(std::string const& value)
    {
        if (value.empty()) return {};
        int const needed = MultiByteToWideChar(CP_UTF8, 0, value.data(),
            static_cast<int>(value.size()), nullptr, 0);
        EXPECT(needed > 0);
        std::wstring wide(static_cast<std::size_t>(needed), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
            wide.data(), needed);
        return fs::path(wide);
    }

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

    DiffCaptureRequest BaseRequest(std::string const& projectId, std::string const& publicationId,
                                   std::string const& path, std::string const& baseline,
                                   std::string const& proposed)
    {
        DiffCaptureRequest req;
        req.publicationId = publicationId;
        req.projectId = projectId;
        req.taskId = "task-1";
        req.attemptId = "attempt-1";
        req.cliId = "claude-code";
        req.limits = DiffContentStore::DefaultLimits();
        DiffFileInput file;
        file.relativePath = path;
        file.baselineBytes = baseline;
        file.proposedBytes = proposed;
        file.baselineSha256 = Sha256Hex(baseline).value_or(std::string{});
        file.proposedSha256 = Sha256Hex(proposed).value_or(std::string{});
        req.files.push_back(std::move(file));
        return req;
    }

    DiffCaptureRequest SingleRevisionRequest(std::string const& projectId, std::string const& publicationId,
                                             std::string const& path, std::string const& proposed)
    {
        DiffCaptureRequest req;
        req.publicationId = publicationId;
        req.projectId = projectId;
        req.taskId = "task-1";
        req.attemptId = "attempt-1";
        req.cliId = "hermes";
        req.limits = DiffContentStore::DefaultLimits();
        DiffFileInput file;
        file.relativePath = path;
        file.proposedBytes = proposed;
        file.proposedSha256 = Sha256Hex(proposed).value_or(std::string{});
        req.files.push_back(std::move(file));
        return req;
    }

    Storage::DiffContentReferenceRecord FindRole(std::vector<Storage::DiffContentReferenceRecord> const& refs,
                                                 char const* role)
    {
        for (auto const& r : refs)
            if (r.role == role) return r;
        throw std::runtime_error(std::string("No reference with role ") + role);
    }

    // ------------------------------------------------------------------
    void TestCaptureStoresAndReadsVerifiedBytes()
    {
        TempDirGuard dir("capture");
        Storage storage(dir.root / "store.db");
        std::string const project = NewUuid();
        std::string const baseline = "line one\nline two\n";
        std::string const proposed = "line one\nline two changed\nline three\n";

        auto const outcome = DiffContentStore::Capture(
            storage, BaseRequest(project, NewUuid(), "src/sample.cpp", baseline, proposed));
        EXPECT(outcome.committed);
        EXPECT(!outcome.alreadyCommitted);
        EXPECT(outcome.files.size() == 1);
        EXPECT(outcome.files[0].baselineStatus == DiffContentStatus::Available);
        EXPECT(outcome.files[0].proposedStatus == DiffContentStatus::Available);

        auto const refs = storage.LoadDiffContentReferences(project);
        EXPECT(refs.size() == 2);
        auto const baseRef = FindRole(refs, "BASELINE");
        auto const propRef = FindRole(refs, "PROPOSED");

        auto const baseRead = DiffContentStore::Read(storage, baseRef.refId);
        EXPECT(baseRead.status == DiffContentStatus::Available);
        EXPECT(baseRead.bytes.has_value() && *baseRead.bytes == baseline);
        auto const propRead = DiffContentStore::Read(storage, propRef.refId);
        EXPECT(propRead.bytes.has_value() && *propRead.bytes == proposed);

        // The managed bytes are encrypted at rest: the plaintext is not in the file.
        auto const blobs = storage.LoadDiffContentBlobs(project);
        EXPECT(blobs.size() == 2);
        for (auto const& blob : blobs)
        {
            std::string const stored = ReadTextFile(Utf8ToPath(blob.storedPath));
            EXPECT(stored.find("line two changed") == std::string::npos);
            EXPECT(stored.find("line one") == std::string::npos);
        }

        auto const inspection = DiffContentStore::Inspect(storage, project, propRef.publicationId);
        EXPECT(inspection.entries.size() == 2);
        for (auto const& entry : inspection.entries)
        {
            EXPECT(entry.contentPresent);
            EXPECT(entry.protectedContent == false);
        }
    }

    // ------------------------------------------------------------------
    void TestDeduplicationWithinProject()
    {
        TempDirGuard dir("dedup");
        Storage storage(dir.root / "store.db");
        std::string const project = NewUuid();
        std::string const content = "same content for both publications\n";

        auto const first = DiffContentStore::Capture(
            storage, SingleRevisionRequest(project, NewUuid(), "a.txt", content));
        auto const second = DiffContentStore::Capture(
            storage, SingleRevisionRequest(project, NewUuid(), "b.txt", content));
        EXPECT(first.committed && second.committed);
        EXPECT(second.deduplicatedBytes == content.size());
        EXPECT(storage.LoadDiffContentBlobs(project).size() == 1);
        EXPECT(storage.DiffContentProjectBytes(project) == content.size());
    }

    // ------------------------------------------------------------------
    void TestHashVerificationOnReadAndIntegrityFailure()
    {
        TempDirGuard dir("integrity");
        Storage storage(dir.root / "store.db");
        std::string const project = NewUuid();
        EXPECT(DiffContentStore::Capture(
            storage, SingleRevisionRequest(project, NewUuid(), "file.txt", "integrity content\n")).committed);

        auto const refs = storage.LoadDiffContentReferences(project);
        EXPECT(refs.size() == 1);
        auto const blobs = storage.LoadDiffContentBlobs(project);
        EXPECT(blobs.size() == 1);
        fs::path const blobPath = Utf8ToPath(blobs[0].storedPath);

        // Corrupt the ciphertext. A read must report an integrity failure, not bytes.
        std::string bytes = ReadTextFile(blobPath);
        EXPECT(bytes.size() > 120);
        bytes[bytes.size() - 5] = static_cast<char>(bytes[bytes.size() - 5] ^ 0x5A);
        WriteTextFile(blobPath, bytes);

        auto const corrupt = DiffContentStore::Read(storage, refs[0].refId);
        EXPECT(corrupt.status == DiffContentStatus::IntegrityFailed);
        EXPECT(!corrupt.bytes.has_value());

        // A missing blob is distinguished from a corrupt one.
        fs::remove(blobPath);
        auto const missing = DiffContentStore::Read(storage, refs[0].refId);
        EXPECT(missing.status == DiffContentStatus::Missing);
        EXPECT(!missing.bytes.has_value());
    }

    // ------------------------------------------------------------------
    void TestPolicyModes()
    {
        TempDirGuard dir("policy");
        Storage storage(dir.root / "store.db");

        // Metadata only: references, no bytes.
        std::string const metadata = NewUuid();
        DiffContentStore::SetProjectPolicy(storage, metadata, DiffRetentionPolicy::MetadataOnly);
        auto const metaOutcome = DiffContentStore::Capture(
            storage, BaseRequest(metadata, NewUuid(), "a.txt", "old\n", "new\n"));
        EXPECT(metaOutcome.committed);
        EXPECT(metaOutcome.files[0].proposedStatus == DiffContentStatus::MetadataOnly);
        EXPECT(storage.LoadDiffContentBlobs(metadata).empty());
        auto const metaRefs = storage.LoadDiffContentReferences(metadata);
        EXPECT(metaRefs.size() == 2);
        for (auto const& ref : metaRefs) EXPECT(ref.retentionClass == "METADATA_ONLY");
        EXPECT(DiffContentStore::Read(storage, metaRefs[0].refId).status ==
               DiffContentStatus::MetadataOnly);

        // Temporary inspection: content, with a short expiry.
        std::string const temporary = NewUuid();
        DiffContentStore::SetProjectPolicy(storage, temporary, DiffRetentionPolicy::TemporaryInspection);
        auto const tempOutcome = DiffContentStore::Capture(
            storage, BaseRequest(temporary, NewUuid(), "a.txt", "old\n", "new\n"));
        EXPECT(tempOutcome.files[0].proposedStatus == DiffContentStatus::Temporary);
        auto const tempRefs = storage.LoadDiffContentReferences(temporary);
        EXPECT(tempRefs[0].retentionClass == "TEMPORARY");
        EXPECT(!tempRefs[0].expiresAtUtc.empty());
        EXPECT(DiffContentStore::Read(storage, tempRefs[0].refId).status ==
               DiffContentStatus::Temporary);

        // Bounded durable: content available.
        std::string const durable = NewUuid();
        auto const durableOutcome = DiffContentStore::Capture(
            storage, BaseRequest(durable, NewUuid(), "a.txt", "old\n", "new\n"));
        EXPECT(durableOutcome.files[0].proposedStatus == DiffContentStatus::Available);

        // An unrecognised stored policy fails closed instead of silently defaulting.
        std::string const unknown = NewUuid();
        storage.SetDiffContentPolicy(unknown, "NOT_A_POLICY");
        auto const refused = DiffContentStore::Capture(
            storage, BaseRequest(unknown, NewUuid(), "a.txt", "old\n", "new\n"));
        EXPECT(!refused.committed);
        EXPECT(!refused.reasonEn.empty());
        EXPECT(storage.LoadDiffContentBlobs(unknown).empty());
    }

    // ------------------------------------------------------------------
    void TestSizeLimits()
    {
        TempDirGuard dir("limits");
        Storage storage(dir.root / "store.db");

        // Per file.
        std::string const perFile = NewUuid();
        auto fileReq = BaseRequest(perFile, NewUuid(), "big.txt", std::string(8, 'a'), std::string(10, 'b'));
        fileReq.limits = DiffContentStore::DefaultLimits();
        fileReq.limits.maxFileBytes = 4;
        auto const fileOutcome = DiffContentStore::Capture(storage, fileReq);
        EXPECT(fileOutcome.committed);
        EXPECT(fileOutcome.files[0].baselineStatus == DiffContentStatus::SizeLimit);
        EXPECT(fileOutcome.files[0].proposedStatus == DiffContentStatus::SizeLimit);
        EXPECT(storage.LoadDiffContentBlobs(perFile).empty());

        // Per publication: the first 5 bytes fit in 8, the second does not.
        std::string const perPublication = NewUuid();
        DiffCaptureRequest pubReq;
        pubReq.publicationId = NewUuid();
        pubReq.projectId = perPublication;
        pubReq.taskId = "task-1";
        pubReq.attemptId = "attempt-1";
        pubReq.limits = DiffContentStore::DefaultLimits();
        pubReq.limits.maxPublicationBytes = 8;
        for (int i = 0; i < 2; ++i)
        {
            DiffFileInput file;
            file.relativePath = "f" + std::to_string(i) + ".txt";
            file.proposedBytes = std::string(5, 'x');
            file.proposedSha256 = Sha256Hex(*file.proposedBytes).value_or(std::string{});
            pubReq.files.push_back(std::move(file));
        }
        auto const pubOutcome = DiffContentStore::Capture(storage, pubReq);
        EXPECT(pubOutcome.files.size() == 2);
        EXPECT(pubOutcome.files[0].proposedStatus == DiffContentStatus::Available);
        EXPECT(pubOutcome.files[1].proposedStatus == DiffContentStatus::SizeLimit);

        // Per project: a 3-byte baseline is admitted, the 4-byte proposed revision is not.
        std::string const perProject = NewUuid();
        auto projectReq = BaseRequest(perProject, NewUuid(), "p.txt", "abc", "abcd");
        projectReq.limits = DiffContentStore::DefaultLimits();
        projectReq.limits.maxProjectBytes = 6;
        auto const projectOutcome = DiffContentStore::Capture(storage, projectReq);
        EXPECT(projectOutcome.files[0].baselineStatus == DiffContentStatus::Available);
        EXPECT(projectOutcome.files[0].proposedStatus == DiffContentStatus::SizeLimit);
    }

    // ------------------------------------------------------------------
    void TestSensitiveAndBinaryExclusion()
    {
        TempDirGuard dir("excluded");
        Storage storage(dir.root / "store.db");
        std::string const project = NewUuid();

        for (std::string const& path : { std::string(".env"), std::string("config/id_rsa"),
                                         std::string("certs/server.pem") })
        {
            auto const outcome = DiffContentStore::Capture(
                storage, BaseRequest(project, NewUuid(), path, "secret\n", "other secret\n"));
            EXPECT(outcome.committed);
            EXPECT(outcome.files[0].proposedStatus == DiffContentStatus::SensitiveExcluded);
        }
        EXPECT(storage.LoadDiffContentBlobs(project).empty());

        EXPECT(DiffContentStore::IsSensitivePath(".env"));
        EXPECT(DiffContentStore::IsSensitivePath("a/b/private.key"));
        EXPECT(DiffContentStore::IsSensitivePath("home/user/.ssh/config"));
        EXPECT(!DiffContentStore::IsSensitivePath("src/main.cpp"));

        // Binary content gets a metadata record, never a misleading text diff.
        std::string const binary("PNG\0\1\2\3data", 11);
        DiffCaptureRequest binaryReq;
        binaryReq.publicationId = NewUuid();
        binaryReq.projectId = project;
        binaryReq.taskId = "task-1";
        binaryReq.attemptId = "attempt-1";
        binaryReq.limits = DiffContentStore::DefaultLimits();
        DiffFileInput binaryFile;
        binaryFile.relativePath = "assets/logo.png";
        binaryFile.proposedBytes = binary;
        binaryReq.files.push_back(std::move(binaryFile));
        auto const binaryOutcome = DiffContentStore::Capture(storage, binaryReq);
        EXPECT(binaryOutcome.files[0].proposedStatus == DiffContentStatus::BinaryUnsupported);
        EXPECT(storage.LoadDiffContentBlobs(project).empty());
    }

    // ------------------------------------------------------------------
    void TestProjectIsolationAndReclaim()
    {
        TempDirGuard dir("isolation");
        Storage storage(dir.root / "store.db");
        std::string const projectA = NewUuid();
        std::string const projectB = NewUuid();
        std::string const content = "shared bytes across projects\n";

        auto reqA = SingleRevisionRequest(projectA, NewUuid(), "x.txt", content);
        reqA.capturedAtUtc = "2000-01-01T00:00:00.000Z"; // already expired
        auto const outA = DiffContentStore::Capture(storage, reqA);
        auto const outB = DiffContentStore::Capture(
            storage, SingleRevisionRequest(projectB, NewUuid(), "x.txt", content));
        EXPECT(outA.committed && outB.committed);

        auto const blobsA = storage.LoadDiffContentBlobs(projectA);
        auto const blobsB = storage.LoadDiffContentBlobs(projectB);
        EXPECT(blobsA.size() == 1 && blobsB.size() == 1);
        EXPECT(blobsA[0].storedPath != blobsB[0].storedPath);

        auto const reclaim = DiffContentStore::Reclaim(storage, projectA, false);
        EXPECT(reclaim.removedBlobs == 1);
        EXPECT(storage.LoadDiffContentBlobs(projectA).empty());
        EXPECT(storage.LoadDiffContentBlobs(projectB).size() == 1);

        auto const refsB = storage.LoadDiffContentReferences(projectB);
        EXPECT(DiffContentStore::Read(storage, refsB[0].refId).status ==
               DiffContentStatus::Available);

        auto const refsA = storage.LoadDiffContentReferences(projectA);
        EXPECT(DiffContentStore::Read(storage, refsA[0].refId).status ==
               DiffContentStatus::Expired);
    }

    // ------------------------------------------------------------------
    void TestProtectedContentSurvivesPressure()
    {
        TempDirGuard dir("protected");
        Storage storage(dir.root / "store.db");
        std::string const project = NewUuid();

        auto looseReq = SingleRevisionRequest(project, NewUuid(), "loose.txt", "loose content\n");
        looseReq.capturedAtUtc = "2000-01-01T00:00:00.000Z";
        auto protectedReq = SingleRevisionRequest(project, NewUuid(), "evidence.txt",
                                                  "acceptance evidence content\n");
        protectedReq.capturedAtUtc = "2000-01-01T00:00:00.000Z";
        protectedReq.acceptanceEvidence = true;
        EXPECT(DiffContentStore::Capture(storage, looseReq).committed);
        EXPECT(DiffContentStore::Capture(storage, protectedReq).committed);

        DiffContentLimits pressure = DiffContentStore::DefaultLimits();
        pressure.maxProjectBytes = 1; // forces the pressure branch
        auto const reclaim = DiffContentStore::Reclaim(storage, project, false, pressure);
        EXPECT(reclaim.overProjectLimit);

        auto const blobs = storage.LoadDiffContentBlobs(project);
        EXPECT(blobs.size() == 1);
        EXPECT(blobs[0].contentHash ==
               Sha256Hex("acceptance evidence content\n").value_or(std::string{}));

        bool sawProtected = false;
        for (auto const& ref : storage.LoadDiffContentReferences(project))
        {
            if (ref.relativePath != "evidence.txt") continue;
            sawProtected = true;
            EXPECT(ref.protectedContent);
            auto const read = DiffContentStore::Read(storage, ref.refId);
            EXPECT(read.status == DiffContentStatus::Available);
            EXPECT(read.bytes.has_value());
        }
        EXPECT(sawProtected);
    }

    // ------------------------------------------------------------------
    void TestIdempotentRecapture()
    {
        TempDirGuard dir("idempotent");
        Storage storage(dir.root / "store.db");
        std::string const project = NewUuid();
        auto const request = BaseRequest(project, NewUuid(), "same.txt", "a\n", "b\n");

        auto const first = DiffContentStore::Capture(storage, request);
        EXPECT(first.committed && !first.alreadyCommitted);
        auto const second = DiffContentStore::Capture(storage, request);
        EXPECT(second.committed && second.alreadyCommitted);
        EXPECT(storage.LoadDiffContentReferences(project).size() == 2);
        EXPECT(storage.LoadDiffContentBlobs(project).size() == 2);
    }

    // ------------------------------------------------------------------
    void TestCrashRecoveryOfPendingCapture()
    {
        TempDirGuard dir("recovery");
        fs::path const dbPath = dir.root / "store.db";
        std::string const project = NewUuid();
        std::string const publication = NewUuid();
        std::string const operation = "diff-capture:" + publication;

        {
            Storage storage(dbPath);
            auto const pending = storage.BeginDiffContentCapture(operation, publication, project);
            EXPECT(pending.state == "PENDING");
            // No commit: this process "ends" here.
        }

        Storage reopened(dbPath);
        auto const recovered = reopened.GetDiffContentCapture(operation);
        EXPECT(recovered.has_value());
        EXPECT(recovered->state == "UNKNOWN");

        // A retry with the same identity completes the capture.
        auto request = SingleRevisionRequest(project, publication, "recovered.txt", "recovered content\n");
        request.operationId = operation;
        auto const retried = DiffContentStore::Capture(reopened, request);
        EXPECT(retried.committed);
        EXPECT(!retried.alreadyCommitted);
        EXPECT(reopened.GetDiffContentCapture(operation)->state == "COMMITTED");
        EXPECT(reopened.LoadDiffContentReferences(project).size() == 1);

        auto const again = DiffContentStore::Capture(reopened, request);
        EXPECT(again.committed && again.alreadyCommitted);
    }

    // ------------------------------------------------------------------
    void TestMigrationOfHistoricalPublications()
    {
        TempDirGuard dir("migration");
        Storage storage(dir.root / "store.db");
        std::string const project = NewUuid();

        PublicationJournalStorageRecord journal;
        journal.publicationId = NewUuid();
        journal.projectId = project;
        journal.taskId = "task-1";
        journal.attemptId = "attempt-1";
        journal.state = "PUBLISHED";
        journal.payloadJson = "{\"artifacts\":[{\"relative_path\":\"a.txt\",\"sha256\":\"deadbeef\"}]}";
        storage.UpsertPublicationJournal(journal);

        auto const outcome = DiffContentStore::MigrateHistoricalPublications(storage, project);
        EXPECT(outcome.migrated == 1);
        EXPECT(outcome.failed == 0);

        auto const refs = storage.LoadDiffContentReferences(project, journal.publicationId);
        EXPECT(refs.size() == 1);
        EXPECT(refs[0].retentionClass == "METADATA_ONLY");
        EXPECT(refs[0].relativePath.empty());
        auto const read = DiffContentStore::Read(storage, refs[0].refId);
        EXPECT(read.status == DiffContentStatus::MetadataOnly);
        EXPECT(!read.bytes.has_value());

        auto const again = DiffContentStore::MigrateHistoricalPublications(storage, project);
        EXPECT(again.migrated == 0);
        EXPECT(again.alreadyMigrated == 1);
        EXPECT(storage.LoadDiffContentReferences(project, journal.publicationId).size() == 1);
    }

    // ------------------------------------------------------------------
    void TestFallbackOnlyOnExactHash()
    {
        TempDirGuard dir("fallback");
        Storage storage(dir.root / "store.db");
        std::string const project = NewUuid();
        std::string const content = "exact fallback content\n";
        EXPECT(DiffContentStore::Capture(
            storage, SingleRevisionRequest(project, NewUuid(), "src/file.txt", content)).committed);

        auto const refs = storage.LoadDiffContentReferences(project);
        EXPECT(refs.size() == 1);
        fs::path const fallbackRoot = dir.root / "fallback";
        WriteTextFile(fallbackRoot / "src" / "file.txt", content);

        // Managed bytes are gone, but the exact hash is present in the fallback.
        auto const blobs = storage.LoadDiffContentBlobs(project);
        fs::remove(Utf8ToPath(blobs[0].storedPath));
        auto const fromFallback = DiffContentStore::ReadFromFallback(storage, refs[0].refId, fallbackRoot);
        EXPECT(fromFallback.status == DiffContentStatus::Temporary);
        EXPECT(fromFallback.bytes.has_value() && *fromFallback.bytes == content);

        // Different current content is never substituted for the recorded revision.
        WriteTextFile(fallbackRoot / "src" / "file.txt", "different\n");
        auto const mismatch = DiffContentStore::ReadFromFallback(storage, refs[0].refId, fallbackRoot);
        EXPECT(!mismatch.bytes.has_value());
        EXPECT(mismatch.status == DiffContentStatus::Missing);

        // A metadata-only policy forbids reading content at all.
        DiffContentStore::SetProjectPolicy(storage, project, DiffRetentionPolicy::MetadataOnly);
        auto const denied = DiffContentStore::ReadFromFallback(storage, refs[0].refId, fallbackRoot);
        EXPECT(denied.status == DiffContentStatus::MetadataOnly);
        EXPECT(!denied.bytes.has_value());
    }

    // ------------------------------------------------------------------
    void TestForeignProjectCannotReuseReferenceIdentity()
    {
        TempDirGuard dir("ownership");
        Storage storage(dir.root / "store.db");
        std::string const projectA = NewUuid();
        std::string const projectB = NewUuid();
        std::string const publication = NewUuid();

        EXPECT(DiffContentStore::Capture(
            storage, SingleRevisionRequest(projectA, publication, "owned.txt", "owned by a\n")).committed);

        // A different operation identity reaches the reference-level ownership
        // check rather than the operation-identity check.
        auto foreign = SingleRevisionRequest(projectB, publication, "owned.txt", "owned by b\n");
        foreign.operationId = "second-attempt-" + NewUuid();
        auto const conflict = DiffContentStore::Capture(storage, foreign);
        EXPECT(!conflict.committed);
        EXPECT(!conflict.reasonEn.empty());

        auto const refsA = storage.LoadDiffContentReferences(projectA, publication);
        EXPECT(refsA.size() == 1);
        EXPECT(refsA[0].projectId == projectA);
        EXPECT(storage.LoadDiffContentReferences(projectB).empty());
    }
}

int main()
{
    std::cout << "Running UXE-03 durable diff-content tests...\n";
    Run("DC-A", "Capture stores exact bytes that read back verified and encrypted",
        TestCaptureStoresAndReadsVerifiedBytes);
    Run("DC-B", "Within-project content-addressed deduplication", TestDeduplicationWithinProject);
    Run("DC-C", "Hash verification on read and integrity failure", TestHashVerificationOnReadAndIntegrityFailure);
    Run("DC-D", "Three project policies and an unknown policy fails closed", TestPolicyModes);
    Run("DC-E", "Per-file, per-publication and per-project size limits", TestSizeLimits);
    Run("DC-F", "Sensitive path and binary content exclusion", TestSensitiveAndBinaryExclusion);
    Run("DC-G", "Project isolation and bounded retention reclamation", TestProjectIsolationAndReclaim);
    Run("DC-H", "Protected content survives reclamation under storage pressure",
        TestProtectedContentSurvivesPressure);
    Run("DC-I", "Idempotent re-capture", TestIdempotentRecapture);
    Run("DC-J", "Crash recovery of a pending capture", TestCrashRecoveryOfPendingCapture);
    Run("DC-K", "Historical hash-only publications migrate as metadata-only",
        TestMigrationOfHistoricalPublications);
    Run("DC-L", "Fallback only on an exact hash match and only when policy permits",
        TestFallbackOnlyOnExactHash);
    Run("DC-M", "A reference identity cannot be reused by another project",
        TestForeignProjectCannotReuseReferenceIdentity);

    std::cout << "\nSummary: " << gPassed << " passed, " << gFailures.size() << " failed.\n";
    for (auto const& failure : gFailures) std::cout << "  FAILURE: " << failure << "\n";
    return gFailures.empty() ? 0 : 1;
}
