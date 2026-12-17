// Nonce-bound plan application evidence and the strict sentinel grammar.
//
// These are native oracles for the controller-verified evidence path: a
// single-use nonce, a strict machine-readable echo, controller-issued receipts
// and the all-three release predicate. They drive the real SQLite Storage
// implementation through a thin IContextSynchronizerStore adapter, so the
// single-use transition and restart behaviour are exercised as durable state
// rather than as an in-memory stand-in.

#include "../Mayasaba/Storage.h"
#include "../Mayasaba/ContextSynchronizer.h"
#include "../Mayasaba/CliAdapters.h"
#include "../Mayasaba/NativeIds.h"
#include "../Mayasaba/EvidenceEngine.h"
#include "../Mayasaba/CanonicalJson.h"

#include <array>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <windows.h>
#include <aclapi.h>

namespace ps = mayasaba::plansync;
namespace ad = mayasaba::adapters;
namespace fs = std::filesystem;

#define EXPECT(cond) \
    do { \
        if (!(cond)) { \
            throw std::runtime_error(std::string("Assertion failed: ") + #cond + \
                " at " + __FILE__ + ":" + std::to_string(__LINE__)); \
        } \
    } while (0)

namespace
{
    // ------------------------------------------------------------------
    // Executed-case reporting: the summary is derived from what ran.
    // ------------------------------------------------------------------
    struct Cases
    {
        struct Row { std::string name; bool finished{ false }; };
        std::vector<Row> rows;
        std::size_t failures{ 0 };

        void Run(std::string const& name, void (*body)())
        {
            std::cout << "RUN: " << name << std::endl;
            rows.push_back(Row{ name, false });
            try
            {
                body();
                rows.back().finished = true;
                std::cout << "PASS " << name << std::endl;
            }
            catch (std::exception const& ex)
            {
                ++failures;
                std::cout << "FAIL " << name << ": " << ex.what() << std::endl;
            }
        }

        void Print() const
        {
            std::size_t passed = 0;
            for (auto const& row : rows) if (row.finished) ++passed;
            std::cout << "\n" << passed << " passed, " << failures << " failed of "
                      << rows.size() << " executed" << std::endl;
        }
    };

    Cases& CasesRef()
    {
        static Cases cases;
        return cases;
    }

    // ------------------------------------------------------------------
    // Conversions between the Context Synchronizer's port types and Storage.
    // ------------------------------------------------------------------
    mayasaba::ContextSnapshotRecord ToStorage(ps::PlanContextSnapshot const& s)
    {
        mayasaba::ContextSnapshotRecord r;
        r.snapshotId = s.snapshotId;
        r.projectId = s.projectId;
        r.approvedEpoch = s.approvedEpoch;
        r.contextVersion = s.contextVersion;
        r.graphRevision = s.graphRevision;
        r.purpose = s.purpose;
        r.coverageResult = s.coverageResult;
        r.state = s.state;
        r.canonicalPayload = s.canonicalPayload;
        r.contextDigest = s.contextDigest;
        r.sourceManifestJson = s.sourceManifestJson;
        r.omittedDependenciesJson = s.omittedDependenciesJson;
        r.errorMessage = s.errorMessage;
        r.createdAtUtc = s.createdAtUtc;
        r.updatedAtUtc = s.updatedAtUtc;
        return r;
    }

    ps::PlanContextSnapshot ToPlan(mayasaba::ContextSnapshotRecord const& r)
    {
        ps::PlanContextSnapshot s;
        s.snapshotId = r.snapshotId;
        s.projectId = r.projectId;
        s.approvedEpoch = r.approvedEpoch;
        s.contextVersion = r.contextVersion;
        s.graphRevision = r.graphRevision;
        s.purpose = r.purpose;
        s.coverageResult = r.coverageResult;
        s.state = r.state;
        s.canonicalPayload = r.canonicalPayload;
        s.contextDigest = r.contextDigest;
        s.sourceManifestJson = r.sourceManifestJson;
        s.omittedDependenciesJson = r.omittedDependenciesJson;
        s.errorMessage = r.errorMessage;
        s.createdAtUtc = r.createdAtUtc;
        s.updatedAtUtc = r.updatedAtUtc;
        return s;
    }

    mayasaba::ContextApplicationRecord ToStorage(ps::PlanContextApplication const& a)
    {
        mayasaba::ContextApplicationRecord r;
        r.applicationId = a.applicationId;
        r.snapshotId = a.snapshotId;
        r.projectId = a.projectId;
        r.approvedEpoch = a.approvedEpoch;
        r.contextDigest = a.contextDigest;
        r.cliKey = a.cliKey;
        r.sessionId = a.sessionId;
        r.state = a.state;
        r.envelopeId = a.envelopeId;
        r.observationMethod = a.observationMethod;
        r.errorMessage = a.errorMessage;
        r.appliedAtUtc = a.appliedAtUtc;
        r.updatedAtUtc = a.updatedAtUtc;
        return r;
    }

    ps::PlanContextApplication ToPlan(mayasaba::ContextApplicationRecord const& r)
    {
        ps::PlanContextApplication a;
        a.applicationId = r.applicationId;
        a.snapshotId = r.snapshotId;
        a.projectId = r.projectId;
        a.approvedEpoch = r.approvedEpoch;
        a.contextDigest = r.contextDigest;
        a.cliKey = r.cliKey;
        a.sessionId = r.sessionId;
        a.state = r.state;
        a.envelopeId = r.envelopeId;
        a.observationMethod = r.observationMethod;
        a.errorMessage = r.errorMessage;
        a.appliedAtUtc = r.appliedAtUtc;
        a.updatedAtUtc = r.updatedAtUtc;
        return a;
    }

    mayasaba::PlanApplicationNonceRecord ToStorage(ps::ApplicationNonce const& n)
    {
        mayasaba::PlanApplicationNonceRecord r;
        r.nonce = n.nonce;
        r.barrierId = n.barrierId;
        r.projectId = n.projectId;
        r.requestId = n.requestId;
        r.cliKey = n.cliKey;
        r.sessionId = n.sessionId;
        r.approvedEpoch = n.approvedEpoch;
        r.graphRevision = n.graphRevision;
        r.planDigest = n.planDigest;
        r.contextDigest = n.contextDigest;
        r.snapshotDigest = n.snapshotDigest;
        r.state = n.state;
        r.consumedReceiptId = n.consumedReceiptId;
        r.issuedAtUtc = n.issuedAtUtc;
        r.consumedAtUtc = n.consumedAtUtc;
        return r;
    }

    ps::ApplicationNonce ToPlan(mayasaba::PlanApplicationNonceRecord const& r)
    {
        ps::ApplicationNonce n;
        n.nonce = r.nonce;
        n.barrierId = r.barrierId;
        n.projectId = r.projectId;
        n.requestId = r.requestId;
        n.cliKey = r.cliKey;
        n.sessionId = r.sessionId;
        n.approvedEpoch = r.approvedEpoch;
        n.graphRevision = r.graphRevision;
        n.planDigest = r.planDigest;
        n.contextDigest = r.contextDigest;
        n.snapshotDigest = r.snapshotDigest;
        n.state = r.state;
        n.consumedReceiptId = r.consumedReceiptId;
        n.issuedAtUtc = r.issuedAtUtc;
        n.consumedAtUtc = r.consumedAtUtc;
        return n;
    }

    mayasaba::PlanApplicationReceiptRecord ToStorage(ps::ApplicationReceipt const& a)
    {
        mayasaba::PlanApplicationReceiptRecord r;
        r.receiptId = a.receiptId;
        r.barrierId = a.barrierId;
        r.projectId = a.projectId;
        r.requestId = a.requestId;
        r.cliKey = a.cliKey;
        r.sessionId = a.sessionId;
        r.approvedEpoch = a.approvedEpoch;
        r.graphRevision = a.graphRevision;
        r.planDigest = a.planDigest;
        r.contextDigest = a.contextDigest;
        r.snapshotDigest = a.snapshotDigest;
        r.nonce = a.nonce;
        r.receiptState = a.receiptState;
        r.observationMethod = a.observationMethod;
        r.evidenceDigest = a.evidenceDigest;
        r.failureReasonEn = a.failureReasonEn;
        r.appliedAtUtc = a.appliedAtUtc;
        r.createdAtUtc = a.createdAtUtc;
        return r;
    }

    ps::ApplicationReceipt ToPlan(mayasaba::PlanApplicationReceiptRecord const& r)
    {
        ps::ApplicationReceipt a;
        a.receiptId = r.receiptId;
        a.barrierId = r.barrierId;
        a.projectId = r.projectId;
        a.requestId = r.requestId;
        a.cliKey = r.cliKey;
        a.sessionId = r.sessionId;
        a.approvedEpoch = r.approvedEpoch;
        a.graphRevision = r.graphRevision;
        a.planDigest = r.planDigest;
        a.contextDigest = r.contextDigest;
        a.snapshotDigest = r.snapshotDigest;
        a.nonce = r.nonce;
        a.receiptState = r.receiptState;
        a.observationMethod = r.observationMethod;
        a.evidenceDigest = r.evidenceDigest;
        a.failureReasonEn = r.failureReasonEn;
        a.appliedAtUtc = r.appliedAtUtc;
        a.createdAtUtc = r.createdAtUtc;
        return a;
    }

    // The Context Synchronizer's persistence port over the real SQLite store.
    // Every owning record goes through Storage; nothing is held in memory, so a
    // reopened Storage is a genuine restart.
    class SqliteContextStore final : public ps::IContextSynchronizerStore
    {
    public:
        explicit SqliteContextStore(mayasaba::Storage& storage) : storage_(storage) {}

        bool CreateContextSnapshot(ps::PlanContextSnapshot const& snapshot, std::string& errorEn) override
        {
            try { storage_.CreateContextSnapshot(ToStorage(snapshot)); return true; }
            catch (std::exception const& ex) { errorEn = ex.what(); return false; }
        }

        std::optional<ps::PlanContextSnapshot> LoadContextSnapshot(std::string const& snapshotId) const override
        {
            auto const record = storage_.LoadContextSnapshot(snapshotId);
            if (!record) return std::nullopt;
            return ToPlan(*record);
        }

        std::optional<ps::PlanContextSnapshot> LoadContextSnapshotByDigest(
            std::string const& projectId, std::uint64_t approvedEpoch,
            std::string const& contextDigest) const override
        {
            auto const record = storage_.LoadContextSnapshotByDigest(projectId, approvedEpoch, contextDigest);
            if (!record) return std::nullopt;
            return ToPlan(*record);
        }

        std::vector<ps::PlanContextSnapshot> LoadContextSnapshots(std::string const& projectId) const override
        {
            std::vector<ps::PlanContextSnapshot> out;
            for (auto const& record : storage_.LoadContextSnapshots(projectId)) out.push_back(ToPlan(record));
            return out;
        }

        bool SaveContextApplication(ps::PlanContextApplication const& application, std::string& errorEn) override
        {
            try { storage_.UpsertContextApplication(ToStorage(application)); return true; }
            catch (std::exception const& ex) { errorEn = ex.what(); return false; }
        }

        std::vector<ps::PlanContextApplication> LoadContextApplicationsForSnapshot(
            std::string const& snapshotId) const override
        {
            std::vector<ps::PlanContextApplication> out;
            for (auto const& record : storage_.LoadContextApplicationsForSnapshot(snapshotId))
                out.push_back(ToPlan(record));
            return out;
        }

        ps::ContextBarrierQuery QueryContextBarrier(
            std::string const& projectId, std::uint64_t approvedEpoch,
            std::string const& contextDigest) const override
        {
            ps::ContextBarrierQuery out;
            auto const status = storage_.QueryContextBarrier(projectId, approvedEpoch, contextDigest);
            out.allApplied = status.allApplied;
            out.snapshotFound = status.snapshotFound;
            out.snapshotValid = status.snapshotValid;
            out.completeCoverage = status.completeCoverage;
            out.snapshotId = status.snapshotId;
            out.missingOrStaleClis = status.missingOrStaleClis;
            out.reasonEn = status.reasonEn;
            return out;
        }

        bool AllThreeContextApplied(
            std::string const& projectId, std::uint64_t approvedEpoch,
            std::string const& contextDigest) const override
        {
            return storage_.AllThreeContextApplied(projectId, approvedEpoch, contextDigest);
        }

        ps::ContextInvalidationResult InvalidateProjectContexts(
            std::string const& projectId, std::optional<std::uint64_t> approvedEpoch,
            std::string const& reason) override
        {
            ps::ContextInvalidationResult out;
            try
            {
                out.snapshotsInvalidated = storage_.InvalidateProjectContexts(projectId, approvedEpoch, reason);
                out.ok = true;
            }
            catch (std::exception const& ex)
            {
                out.ok = false;
                out.errorEn = ex.what();
            }
            return out;
        }

        bool CreateApplicationNonce(ps::ApplicationNonce const& nonce, std::string& errorEn) override
        {
            try { storage_.CreateApplicationNonce(ToStorage(nonce)); return true; }
            catch (std::exception const& ex) { errorEn = ex.what(); return false; }
        }

        std::optional<ps::ApplicationNonce> LoadApplicationNonce(std::string const& nonce) const override
        {
            auto const record = storage_.LoadApplicationNonce(nonce);
            if (!record) return std::nullopt;
            return ToPlan(*record);
        }

        ps::ApplicationEvidenceStoreResult RecordApplicationEvidence(
            ps::ApplicationNonce const& expected, ps::ApplicationReceipt const& receipt,
            std::string& errorEn) override
        {
            ps::ApplicationEvidenceStoreResult out;
            try
            {
                auto const stored = storage_.RecordPlanApplicationEvidence(
                    ToStorage(expected), ToStorage(receipt));
                out.ok = stored.ok;
                out.duplicate = stored.duplicate;
                out.replayed = stored.replayed;
                out.nonceAccepted = stored.nonceAccepted;
                out.errorCode = stored.errorCode;
                out.reasonEn = stored.reasonEn;
                if (stored.receipt) out.receipt = ToPlan(*stored.receipt);
                if (stored.nonce) out.nonce = ToPlan(*stored.nonce);
            }
            catch (std::exception const& ex)
            {
                errorEn = ex.what();
                out.errorCode = "INTERNAL_ERROR";
                out.reasonEn = ex.what();
            }
            return out;
        }

        std::vector<ps::ApplicationReceipt> LoadApplicationReceipts(std::string const& barrierId) const override
        {
            std::vector<ps::ApplicationReceipt> out;
            for (auto const& record : storage_.LoadPlanApplicationReceipts(barrierId))
                out.push_back(ToPlan(record));
            return out;
        }

    private:
        mayasaba::Storage& storage_;
    };

    // ------------------------------------------------------------------
    // Fixture identities.
    // ------------------------------------------------------------------
    struct Fixture
    {
        std::string barrierId;
        std::string projectId;
        std::string requestId;
        std::uint64_t approvedEpoch{ 7 };
        std::uint64_t graphRevision{ 3 };
        std::string planDigest{ "plan-digest-0001" };
        std::string contextDigest{ "context-digest-0001" };
        std::string snapshotDigest{ "snapshot-digest-0001" };
        std::array<std::string, 3> sessions{ "sess-hermes", "sess-kilo", "sess-claude" };
        std::array<std::string, 3> cliKeys{ "hermes", "kilo-code", "claude-code" };
    };

    Fixture MakeFixture(mayasaba::Storage& storage, std::string const& tag)
    {
        Fixture f;
        f.barrierId = mayasaba::NewUuid();
        f.projectId = "proj-" + tag;
        f.requestId = mayasaba::NewUuid();
        storage.BindProject(f.projectId, "Evidence " + tag, "C:/Projects/Evidence" + tag);
        return f;
    }

    ps::ApplicationNonceRequest NonceRequest(Fixture const& f, std::size_t cliIndex)
    {
        ps::ApplicationNonceRequest request;
        request.barrierId = f.barrierId;
        request.projectId = f.projectId;
        request.requestId = f.requestId;
        request.cliKey = f.cliKeys[cliIndex];
        request.sessionId = f.sessions[cliIndex];
        request.approvedEpoch = f.approvedEpoch;
        request.graphRevision = f.graphRevision;
        request.planDigest = f.planDigest;
        request.contextDigest = f.contextDigest;
        request.snapshotDigest = f.snapshotDigest;
        return request;
    }

    ps::ApplicationNonce MustIssue(ps::ContextSynchronizer& sync, Fixture const& f, std::size_t cliIndex)
    {
        auto const issued = sync.IssueApplicationNonce(NonceRequest(f, cliIndex));
        EXPECT(issued.ok);
        EXPECT(issued.value.has_value());
        EXPECT(issued.value->state == "ISSUED");
        EXPECT(issued.value->nonce.size() == 64);
        return *issued.value;
    }

    ps::PlanApplicationEvidenceSubmission MakeSubmission(
        ps::ApplicationNonce const& nonce, Fixture const& f, std::size_t cliIndex)
    {
        ps::PlanApplicationEvidenceSubmission s;
        s.expectedNonce = nonce.nonce;
        s.barrierId = f.barrierId;
        s.projectId = f.projectId;
        s.requestId = f.requestId;
        s.cliKey = f.cliKeys[cliIndex];
        s.sessionId = f.sessions[cliIndex];
        s.approvedEpoch = f.approvedEpoch;
        s.graphRevision = f.graphRevision;
        s.planDigest = f.planDigest;
        s.contextDigest = f.contextDigest;
        s.snapshotDigest = f.snapshotDigest;
        s.turnSucceeded = true;
        s.echo.sentinelPresent = true;
        s.echo.nonce = nonce.nonce;
        s.echo.barrierId = f.barrierId;
        s.echo.epoch = std::to_string(f.approvedEpoch);
        s.echo.graphRevision = std::to_string(f.graphRevision);
        s.echo.planDigest = f.planDigest;
        s.echo.contextDigest = f.contextDigest;
        return s;
    }

    ps::ApplicationBarrierBaseline Baseline(Fixture const& f)
    {
        ps::ApplicationBarrierBaseline b;
        b.barrierId = f.barrierId;
        b.approvedEpoch = f.approvedEpoch;
        b.graphRevision = f.graphRevision;
        b.planDigest = f.planDigest;
        b.contextDigest = f.contextDigest;
        b.snapshotDigest = f.snapshotDigest;
        b.cliKeys = f.cliKeys;
        b.sessionIds = f.sessions;
        return b;
    }

    std::size_t AppliedReceiptCount(mayasaba::Storage& storage, std::string const& barrierId)
    {
        std::size_t count = 0;
        for (auto const& r : storage.LoadPlanApplicationReceipts(barrierId))
            if (r.receiptState == "APPLIED") ++count;
        return count;
    }

    fs::path MakeTempFolder()
    {
        wchar_t buffer[MAX_PATH]{};
        DWORD const length = GetTempPathW(MAX_PATH, buffer);
        EXPECT(length > 0 && length < MAX_PATH);
        auto folder = fs::path(buffer) / ("mayasaba-evidence-" + mayasaba::NewUuid());
        fs::create_directories(folder);
        return folder;
    }

    // Restricts a directory so its contents cannot be listed, and restores the
    // original DACL on destruction. The deny ACE precedes the allow ACE, so the
    // listing right is denied while WRITE_DAC stays available to undo it.
    class ReadDeniedDirectory
    {
    public:
        explicit ReadDeniedDirectory(fs::path const& directory) : path_(directory.wstring())
        {
            PSECURITY_DESCRIPTOR original = nullptr;
            if (GetNamedSecurityInfoW(path_.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                      nullptr, nullptr, nullptr, nullptr, &original) != ERROR_SUCCESS)
            {
                throw std::runtime_error("Could not read the test directory DACL.");
            }
            original_.reset(original);

            BYTE worldSidBuffer[SECURITY_MAX_SID_SIZE]{};
            DWORD worldSidSize = sizeof(worldSidBuffer);
            if (!CreateWellKnownSid(WinWorldSid, nullptr, worldSidBuffer, &worldSidSize))
            {
                throw std::runtime_error("Could not create the world SID.");
            }

            EXPLICIT_ACCESSW entries[2]{};
            entries[0].grfAccessPermissions = FILE_LIST_DIRECTORY;
            entries[0].grfAccessMode = DENY_ACCESS;
            entries[0].grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
            entries[0].Trustee.TrusteeForm = TRUSTEE_IS_SID;
            entries[0].Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
            entries[0].Trustee.ptstrName = reinterpret_cast<LPWSTR>(worldSidBuffer);

            entries[1].grfAccessPermissions = FILE_ALL_ACCESS;
            entries[1].grfAccessMode = SET_ACCESS;
            entries[1].grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
            entries[1].Trustee = entries[0].Trustee;

            PACL restricted = nullptr;
            if (SetEntriesInAclW(2, entries, nullptr, &restricted) != ERROR_SUCCESS)
            {
                throw std::runtime_error("Could not build the restricted DACL.");
            }
            DWORD const applied = SetNamedSecurityInfoW(const_cast<LPWSTR>(path_.c_str()), SE_FILE_OBJECT,
                DACL_SECURITY_INFORMATION, nullptr, nullptr, restricted, nullptr);
            LocalFree(restricted);
            if (applied != ERROR_SUCCESS)
            {
                throw std::runtime_error("Could not apply the restricted DACL.");
            }
        }

        ~ReadDeniedDirectory()
        {
            if (!original_) return;
            PACL dacl = nullptr;
            BOOL present = FALSE;
            BOOL defaulted = FALSE;
            if (!GetSecurityDescriptorDacl(original_.get(), &present, &dacl, &defaulted)) return;
            SetNamedSecurityInfoW(const_cast<LPWSTR>(path_.c_str()), SE_FILE_OBJECT,
                DACL_SECURITY_INFORMATION, nullptr, nullptr, present ? dacl : nullptr, nullptr);
        }

        ReadDeniedDirectory(ReadDeniedDirectory const&) = delete;
        ReadDeniedDirectory& operator=(ReadDeniedDirectory const&) = delete;

    private:
        std::wstring path_;
        std::unique_ptr<void, decltype(&LocalFree)> original_{ nullptr, &LocalFree };
    };
}

// ===========================================================================
// Case bodies
// ===========================================================================

namespace
{
    fs::path g_folder;

    // 1. A nonce is single use; the second presentation is a replay that links
    //    to the original receipt and creates no second APPLIED.
    void CaseNonceSingleUseAndReplay()
    {
        mayasaba::Storage storage(g_folder / "replay.db");
        SqliteContextStore store(storage);
        ps::ContextSynchronizer sync(store);
        Fixture const f = MakeFixture(storage, "replay");

        auto const nonce = MustIssue(sync, f, 0);
        auto const first = sync.VerifyAndConsumeApplicationEvidence(MakeSubmission(nonce, f, 0));
        EXPECT(first.ok);
        EXPECT(first.applied);
        EXPECT(!first.replayed);
        EXPECT(first.receiptState == "APPLIED");
        EXPECT(first.observationMethod.find("exactly one sentinel line parsed") != std::string::npos);

        auto const loaded = store.LoadApplicationNonce(nonce.nonce);
        EXPECT(loaded.has_value());
        EXPECT(loaded->state == "CONSUMED");
        EXPECT(loaded->consumedReceiptId == first.receiptId);

        auto const second = sync.VerifyAndConsumeApplicationEvidence(MakeSubmission(nonce, f, 0));
        EXPECT(second.ok);
        EXPECT(second.replayed);
        // `applied` describes the stored receipt this outcome reports (the
        // original APPLIED one), not whether THIS call created it; `replayed`
        // is the flag that says no second receipt was made.
        EXPECT(second.applied == (second.receiptState == "APPLIED"));
        EXPECT(second.receiptId == first.receiptId);
        EXPECT(AppliedReceiptCount(storage, f.barrierId) == 1);
    }

    // 2. Every bound field is verified. A submission that is internally
    //    consistent but disagrees with the stored nonce is refused.
    void CaseNonceMismatchOnEachBoundField()
    {
        mayasaba::Storage storage(g_folder / "mismatch.db");
        SqliteContextStore store(storage);
        ps::ContextSynchronizer sync(store);
        Fixture const f = MakeFixture(storage, "mismatch");

        struct FieldCase
        {
            char const* name;
            std::function<void(ps::PlanApplicationEvidenceSubmission&, Fixture const&)> mutate;
        };
        std::vector<FieldCase> const fields{
            { "barrierId", [](auto& s, auto const& fx) { s.barrierId = fx.barrierId + "-x"; s.echo.barrierId = s.barrierId; } },
            { "projectId", [](auto& s, auto const& fx) { s.projectId = fx.projectId + "-x"; } },
            { "requestId", [](auto& s, auto const& fx) { s.requestId = fx.requestId + "-x"; } },
            { "cliKey", [](auto& s, auto const&) { s.cliKey = (s.cliKey == "hermes") ? "kilo-code" : "hermes"; } },
            { "sessionId", [](auto& s, auto const&) { s.sessionId = s.sessionId + "-x"; } },
            { "approvedEpoch", [](auto& s, auto const&) { s.approvedEpoch += 1; s.echo.epoch = std::to_string(s.approvedEpoch); } },
            { "graphRevision", [](auto& s, auto const&) { s.graphRevision += 1; s.echo.graphRevision = std::to_string(s.graphRevision); } },
            { "planDigest", [](auto& s, auto const&) { s.planDigest += "-x"; s.echo.planDigest = s.planDigest; } },
            { "contextDigest", [](auto& s, auto const&) { s.contextDigest += "-x"; s.echo.contextDigest = s.contextDigest; } },
            { "snapshotDigest", [](auto& s, auto const&) { s.snapshotDigest += "-x"; } },
        };

        for (auto const& field : fields)
        {
            auto const nonce = MustIssue(sync, f, 0);
            auto submission = MakeSubmission(nonce, f, 0);
            field.mutate(submission, f);
            auto const outcome = sync.VerifyAndConsumeApplicationEvidence(submission);
            EXPECT(!outcome.applied);
            EXPECT(outcome.errorCode == "NONCE_MISMATCH");
            if (outcome.reasonEn.find(field.name) == std::string::npos)
                throw std::runtime_error(
                    std::string("Mismatch on '") + field.name + "' was not named: " + outcome.reasonEn);
            // The nonce is spent, so a correct retry with it cannot succeed.
            auto const retry = sync.VerifyAndConsumeApplicationEvidence(MakeSubmission(nonce, f, 0));
            EXPECT(!retry.applied);
            EXPECT(retry.replayed || retry.errorCode == "NONCE_EXPIRED");
        }
    }

    // 3. The sentinel grammar is strict: absent, duplicated, malformed, non-JSON,
    //    wrong-typed and over-keyed payloads are all ACK-only.
    void CaseSentinelGrammar()
    {
        auto const validPayload =
            std::string("MAYASABA_PLAN_APPLICATION {\"nonce\":\"ab12\",\"barrierId\":\"b-1\","
                        "\"epoch\":7,\"graphRevision\":3,\"planDigest\":\"p-1\","
                        "\"contextDigest\":\"c-1\",\"missing\":[],\"rejected\":[]}");

        auto const valid = ad::ParsePlanApplicationSentinel("prose\n" + validPayload + "\nmore prose");
        EXPECT(valid.sentinelPresent);
        EXPECT(!valid.sentinelAmbiguous);
        EXPECT(valid.nonce == "ab12");
        EXPECT(valid.barrierId == "b-1");
        EXPECT(valid.epoch == "7");
        EXPECT(valid.graphRevision == "3");
        EXPECT(valid.planDigest == "p-1");
        EXPECT(valid.contextDigest == "c-1");
        EXPECT(valid.missing.empty());
        EXPECT(valid.rejected.empty());

        auto const withReferences = ad::ParsePlanApplicationSentinel(
            "MAYASABA_PLAN_APPLICATION {\"nonce\":\"ab12\",\"barrierId\":\"b-1\","
            "\"epoch\":7,\"graphRevision\":3,\"planDigest\":\"p-1\","
            "\"contextDigest\":\"c-1\",\"missing\":[\"req-9\"],\"rejected\":[\"dec-2\"]}");
        EXPECT(withReferences.sentinelPresent);
        EXPECT(withReferences.missing.size() == 1);
        EXPECT(withReferences.rejected.size() == 1);

        std::vector<std::string> const notAccepted{
            "no sentinel here",
            validPayload + "\n" + validPayload,                                    // duplicated
            "MAYASABA_PLAN_APPLICATION {not json}",
            "MAYASABA_PLAN_APPLICATION hello",
            "MAYASABA_PLAN_APPLICATION {\"nonce\":\"ab12\"}",                       // missing keys
            "MAYASABA_PLAN_APPLICATION {\"nonce\":\"ab12\",\"barrierId\":\"b-1\","
            "\"epoch\":\"7\",\"graphRevision\":3,\"planDigest\":\"p-1\","
            "\"contextDigest\":\"c-1\",\"missing\":[],\"rejected\":[]}",           // wrong type
            "MAYASABA_PLAN_APPLICATION {\"nonce\":\"ab12\",\"barrierId\":\"b-1\","
            "\"epoch\":7,\"graphRevision\":3,\"planDigest\":\"p-1\","
            "\"contextDigest\":\"c-1\",\"missing\":[],\"rejected\":[],\"extra\":1}", // extra key
            "MAYASABA_PLAN_APPLICATION {\"nonce\":\"ab12\",\"nonce\":\"cd34\","
            "\"barrierId\":\"b-1\",\"epoch\":7,\"graphRevision\":3,\"planDigest\":\"p-1\","
            "\"contextDigest\":\"c-1\",\"missing\":[],\"rejected\":[]}",           // duplicate key
        };
        for (auto const& text : notAccepted)
        {
            auto const parsed = ad::ParsePlanApplicationSentinel(text);
            EXPECT(!parsed.sentinelPresent);
            EXPECT(!parsed.parseErrorEn.empty());
        }

        auto const ambiguous = ad::ParsePlanApplicationSentinel(validPayload + "\n" + validPayload);
        EXPECT(ambiguous.sentinelAmbiguous);

        // An absent sentinel after a successful turn is recorded as ACK_ONLY and
        // never satisfies the barrier.
        mayasaba::Storage storage(g_folder / "ack.db");
        SqliteContextStore store(storage);
        ps::ContextSynchronizer sync(store);
        Fixture const f = MakeFixture(storage, "ack");
        auto const nonce = MustIssue(sync, f, 0);
        auto submission = MakeSubmission(nonce, f, 0);
        submission.echo = ps::PlanApplicationEcho{};
        auto const outcome = sync.VerifyAndConsumeApplicationEvidence(submission);
        EXPECT(outcome.ok);
        EXPECT(outcome.ackOnly);
        EXPECT(!outcome.applied);
        EXPECT(outcome.receiptState == "ACK_ONLY");
        EXPECT(store.LoadApplicationNonce(nonce.nonce)->state == "CONSUMED");
    }

    // 4. A sentinel that reports missing or rejected references blocks.
    void CaseMissingOrRejectedBlocks()
    {
        mayasaba::Storage storage(g_folder / "missing.db");
        SqliteContextStore store(storage);
        ps::ContextSynchronizer sync(store);
        Fixture const f = MakeFixture(storage, "missing");

        auto const nonce = MustIssue(sync, f, 0);
        auto submission = MakeSubmission(nonce, f, 0);
        submission.echo.missing = { "req-404" };
        submission.echo.rejected = { "dec-410" };
        auto const outcome = sync.VerifyAndConsumeApplicationEvidence(submission);
        EXPECT(outcome.ok);
        EXPECT(!outcome.applied);
        EXPECT(!outcome.ackOnly);
        EXPECT(outcome.receiptState == "BLOCKED");
        EXPECT(outcome.reasonEn.find("missing or rejected") != std::string::npos);

        auto const receipts = storage.LoadPlanApplicationReceipts(f.barrierId);
        EXPECT(receipts.size() == 1);
        EXPECT(receipts[0].receiptState == "BLOCKED");
        EXPECT(receipts[0].observationMethod.find("missing/rejected") != std::string::npos);
    }

    // 5. Three current matching APPLIED receipts satisfy the release predicate;
    //    one ACK_ONLY participant keeps it unsatisfied.
    void CaseAllThreeReleaseAndAckOnlyBlocks()
    {
        mayasaba::Storage storage(g_folder / "release.db");
        SqliteContextStore store(storage);
        ps::ContextSynchronizer sync(store);
        Fixture const f = MakeFixture(storage, "release");

        for (std::size_t i = 0; i < 3; ++i)
        {
            auto const nonce = MustIssue(sync, f, i);
            auto const outcome = sync.VerifyAndConsumeApplicationEvidence(MakeSubmission(nonce, f, i));
            EXPECT(outcome.applied);
            if (i < 2)
            {
                auto const partial = sync.QueryApplicationBarrier(Baseline(f));
                EXPECT(!partial.allApplied);
            }
        }
        auto const released = sync.QueryApplicationBarrier(Baseline(f));
        EXPECT(released.allApplied);
        EXPECT(released.missingOrStaleClis.empty());
        EXPECT(released.receiptCount == 3);

        // A stale baseline does not count even though the receipts are APPLIED.
        auto stale = Baseline(f);
        stale.graphRevision += 1;
        EXPECT(!sync.QueryApplicationBarrier(stale).allApplied);

        // One ACK_ONLY participant blocks a fresh barrier.
        Fixture const g = MakeFixture(storage, "release-ack");
        for (std::size_t i = 0; i < 2; ++i)
        {
            auto const nonce = MustIssue(sync, g, i);
            EXPECT(sync.VerifyAndConsumeApplicationEvidence(MakeSubmission(nonce, g, i)).applied);
        }
        auto const ackNonce = MustIssue(sync, g, 2);
        auto ackSubmission = MakeSubmission(ackNonce, g, 2);
        ackSubmission.echo = ps::PlanApplicationEcho{}; // no sentinel
        auto const ack = sync.VerifyAndConsumeApplicationEvidence(ackSubmission);
        EXPECT(ack.ackOnly);
        auto const blocked = sync.QueryApplicationBarrier(Baseline(g));
        EXPECT(!blocked.allApplied);
        EXPECT(blocked.missingOrStaleClis.size() == 1);
        EXPECT(blocked.missingOrStaleClis[0] == "claude-code");
    }

    // 6. Identical evidence is idempotent: a second nonce for an already APPLIED
    //    participant returns the original receipt instead of a second one.
    void CaseDuplicateEvidenceIdempotency()
    {
        mayasaba::Storage storage(g_folder / "idempotent.db");
        SqliteContextStore store(storage);
        ps::ContextSynchronizer sync(store);
        Fixture const f = MakeFixture(storage, "idempotent");

        auto const firstNonce = MustIssue(sync, f, 0);
        auto const first = sync.VerifyAndConsumeApplicationEvidence(MakeSubmission(firstNonce, f, 0));
        EXPECT(first.applied);

        auto const secondNonce = MustIssue(sync, f, 0);
        auto const second = sync.VerifyAndConsumeApplicationEvidence(MakeSubmission(secondNonce, f, 0));
        EXPECT(second.ok);
        EXPECT(second.duplicate);
        EXPECT(second.applied); // the linked receipt is the original APPLIED one
        EXPECT(second.receiptId == first.receiptId);
        EXPECT(AppliedReceiptCount(storage, f.barrierId) == 1);
        EXPECT(store.LoadApplicationNonce(secondNonce.nonce)->consumedReceiptId == first.receiptId);
    }

    // 7. Restart: an ISSUED nonce is still ISSUED after reopening the store, and
    //    a CONSUMED nonce never becomes usable again.
    void CaseRestartPreservesNonceState()
    {
        auto const dbPath = g_folder / "restart.db";
        std::string nonceValue;
        std::string receiptId;
        Fixture f;

        {
            mayasaba::Storage storage(dbPath);
            SqliteContextStore store(storage);
            ps::ContextSynchronizer sync(store);
            f = MakeFixture(storage, "restart");
            auto const nonce = MustIssue(sync, f, 1);
            nonceValue = nonce.nonce;
        }
        {
            mayasaba::Storage storage(dbPath);
            SqliteContextStore store(storage);
            ps::ContextSynchronizer sync(store);
            auto const loaded = store.LoadApplicationNonce(nonceValue);
            EXPECT(loaded.has_value());
            EXPECT(loaded->state == "ISSUED");
            EXPECT(loaded->consumedReceiptId.empty());

            ps::ApplicationNonce nonce = *loaded;
            auto const outcome = sync.VerifyAndConsumeApplicationEvidence(MakeSubmission(nonce, f, 1));
            EXPECT(outcome.applied);
            receiptId = outcome.receiptId;
        }
        {
            mayasaba::Storage storage(dbPath);
            SqliteContextStore store(storage);
            ps::ContextSynchronizer sync(store);
            auto const loaded = store.LoadApplicationNonce(nonceValue);
            EXPECT(loaded.has_value());
            EXPECT(loaded->state == "CONSUMED");
            EXPECT(loaded->consumedReceiptId == receiptId);

            ps::ApplicationNonce nonce = *loaded;
            auto const replay = sync.VerifyAndConsumeApplicationEvidence(MakeSubmission(nonce, f, 1));
            EXPECT(replay.replayed);
            EXPECT(replay.receiptId == receiptId);
            EXPECT(store.LoadApplicationNonce(nonceValue)->state == "CONSUMED");
            EXPECT(AppliedReceiptCount(storage, f.barrierId) == 1);
        }
    }

    // 8. Workspace enumeration records an unreadable directory as unobserved
    //    evidence with a diagnostic. Dropping it would shrink the manifest
    //    silently and claim coverage the enumeration never had.
    void CaseManifestRecordsUnreadableDirectory()
    {
        fs::path const root = MakeTempFolder();
        {
            std::ofstream(root / "readable.txt") << "readable\n";
            fs::path const denied = root / "denied";
            fs::create_directories(denied);
            std::ofstream(denied / "hidden.txt") << "hidden\n";

            ReadDeniedDirectory guard(denied);

            mayasaba::evidence::CollectionRequest request;
            request.projectId = mayasaba::NewUuid();
            request.taskId = mayasaba::NewUuid();
            request.attemptId = mayasaba::NewUuid();
            request.fencingVersion = 1;
            request.workspaceRoot = root;
            mayasaba::evidence::EvidenceManifest const manifest = mayasaba::evidence::EvidenceEngine::CollectManifest(request);

            EXPECT(manifest.findByRelativePath("readable.txt").has_value());
            auto const unreadable = manifest.findByRelativePath("denied");
            EXPECT(unreadable.has_value());
            EXPECT(unreadable.has_value() && !unreadable->isObserved);
            EXPECT(unreadable.has_value() &&
                   unreadable->diagnosticEn.find("could not read") != std::string::npos);
            EXPECT(!manifest.allObserved());
            EXPECT(manifest.manifestJson.find("denied") != std::string::npos);
            EXPECT(manifest.manifestDigest.size() == 64);
        }
        std::error_code ec;
        fs::remove_all(root, ec);
        EXPECT(!ec);
    }

    // 9. A manifest that cannot be canonicalized is refused, never emitted as
    //    raw bytes with a digest over them.
    void CaseManifestRefusesNonCanonicalBytes()
    {
        mayasaba::evidence::ArtifactEvidence artifact;
        artifact.evidenceId = mayasaba::NewUuid();
        artifact.provenance.projectId = "project-1";
        artifact.provenance.taskId = "task-1";
        artifact.provenance.attemptId = "attempt-1";
        // Not valid UTF-8: a truncated three-byte sequence.
        artifact.provenance.relativePath = std::string("bad-") + "\xE2\x82" + "-name.txt";
        artifact.artifactKind = "TEXT";
        artifact.isObserved = true;
        artifact.sha256 = std::string(64, 'a');

        bool refused = false;
        std::string reason;
        try
        {
            (void)mayasaba::evidence::EvidenceEngine::BuildManifest("project-1", "task-1", "attempt-1", 1,
                                                fs::path("C:/evidence-workspace"), { artifact });
        }
        catch (std::exception const& ex)
        {
            refused = true;
            reason = ex.what();
        }
        EXPECT(refused);
        EXPECT(reason.find("INVALID_UTF8") != std::string::npos);

        // The ordinary path still yields canonical bytes and a real digest.
        artifact.provenance.relativePath = "docs/report.md";
        auto const manifest = mayasaba::evidence::EvidenceEngine::BuildManifest("project-1", "task-1", "attempt-1", 1,
                                                            fs::path("C:/evidence-workspace"), { artifact });
        EXPECT(manifest.manifestDigest.size() == 64);
        auto const canonical = mayasaba::canonical::Canonicalize(manifest.manifestJson);
        EXPECT(canonical.ok());
        EXPECT(canonical.ok() && canonical.bytes == manifest.manifestJson);
    }
}

int main()
{
    g_folder = MakeTempFolder();

    // ------------------------------------------------------------------
    // Controlled mutation note (discriminating assertion for the replay defect)
    //
    // The defect guarded here is a nonce that can produce a second APPLIED.
    // Mutate RecordPlanApplicationEvidence so the CONSUMED branch falls through
    // to the insert path (for example by treating every stored state as ISSUED,
    // or by dropping the `state='ISSUED'` guard on the consume update). The
    // assertion that discriminates it is in CaseNonceSingleUseAndReplay:
    //
    //     EXPECT(second.replayed);
    //     EXPECT(second.receiptId == first.receiptId);
    //     EXPECT(AppliedReceiptCount(storage, f.barrierId) == 1);
    //
    // Under the mutation the second presentation inserts a new receipt, so
    // `replayed` is false and the APPLIED count is two. `second.receiptId ==
    // first.receiptId` alone would also fail, but the count is the assertion
    // that cannot be satisfied by returning a plausible id, because it reads
    // the durable rows rather than the returned value.
    // ------------------------------------------------------------------
    std::cout << "Evidence grammar and nonce tests (replay discrimination: see CaseNonceSingleUseAndReplay)\n";

    Cases& cases = CasesRef();
    cases.Run("nonce single use and replay linkage", &CaseNonceSingleUseAndReplay);
    cases.Run("nonce mismatch on each bound field", &CaseNonceMismatchOnEachBoundField);
    cases.Run("strict sentinel grammar and ACK-only", &CaseSentinelGrammar);
    cases.Run("missing or rejected references block", &CaseMissingOrRejectedBlocks);
    cases.Run("three APPLIED release, one ACK-only blocks", &CaseAllThreeReleaseAndAckOnlyBlocks);
    cases.Run("duplicate evidence idempotency", &CaseDuplicateEvidenceIdempotency);
    cases.Run("restart preserves ISSUED and never reopens CONSUMED", &CaseRestartPreservesNonceState);
    cases.Run("manifest records an unreadable directory", &CaseManifestRecordsUnreadableDirectory);
    cases.Run("manifest refuses non-canonical bytes", &CaseManifestRefusesNonCanonicalBytes);
    cases.Print();

    std::error_code ec;
    fs::remove_all(g_folder, ec);
    return cases.failures == 0 ? 0 : 1;
}
