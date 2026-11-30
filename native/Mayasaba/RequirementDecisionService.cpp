#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS 1
#endif
#include "RequirementDecisionService.h"

#ifdef _WIN32
#include <windows.h>
#if defined(__has_include)
#if __has_include(<winsqlite3.h>)
#include <winsqlite3.h>
#define MAYASABA_HAVE_SYSTEM_WINSQLITE3 1
#endif
#endif
#ifndef MAYASABA_HAVE_SYSTEM_WINSQLITE3
#include "winsqlite3_compat.h"
#endif
#else
#include <sqlite3.h>
#endif

#include <algorithm>
#include <cstdio>
#include <sstream>
#include <unordered_set>

namespace mayasaba::decisions
{
    namespace
    {
        std::string SerializeStringList(std::vector<std::string> const& items)
        {
            std::string out = "[";
            for (std::size_t i = 0; i < items.size(); ++i)
            {
                if (i > 0) out += ",";
                out += JsonQuote(items[i]);
            }
            out += "]";
            return out;
        }

        std::vector<std::string> ParseStringList(std::string_view json)
        {
            std::vector<std::string> result;
            std::size_t i = 0;
            auto skipWs = [&]() {
                while (i < json.size() && (json[i] == ' ' || json[i] == '\t' || json[i] == '\r' || json[i] == '\n'))
                    ++i;
            };
            skipWs();
            if (i >= json.size() || json[i] != '[') return result;
            ++i;
            while (i < json.size())
            {
                skipWs();
                if (i < json.size() && json[i] == ']') break;
                if (i >= json.size() || json[i] != '"') break;
                ++i;
                std::string value;
                while (i < json.size() && json[i] != '"')
                {
                    if (json[i] == '\\' && i + 1 < json.size())
                    {
                        ++i;
                        switch (json[i])
                        {
                        case '"': value.push_back('"'); break;
                        case '\\': value.push_back('\\'); break;
                        case '/': value.push_back('/'); break;
                        case 'b': value.push_back('\b'); break;
                        case 'f': value.push_back('\f'); break;
                        case 'n': value.push_back('\n'); break;
                        case 'r': value.push_back('\r'); break;
                        case 't': value.push_back('\t'); break;
                        case 'u':
                            if (i + 4 < json.size())
                            {
                                unsigned int cp = 0;
#ifdef _MSC_VER
                                sscanf_s(std::string(json.substr(i + 1, 4)).c_str(), "%4x", &cp);
#else
                                std::sscanf(std::string(json.substr(i + 1, 4)).c_str(), "%4x", &cp);
#endif
                                if (cp < 0x80) value.push_back(static_cast<char>(cp));
                                i += 4;
                            }
                            break;
                        default: value.push_back(json[i]); break;
                        }
                    }
                    else
                    {
                        value.push_back(json[i]);
                    }
                    ++i;
                }
                if (i < json.size() && json[i] == '"') ++i;
                result.push_back(std::move(value));
                skipWs();
                if (i < json.size() && json[i] == ',') ++i;
            }
            return result;
        }

        std::string SortedUniqueJsonArray(std::vector<std::string> items)
        {
            std::sort(items.begin(), items.end());
            items.erase(std::unique(items.begin(), items.end()), items.end());
            return SerializeStringList(items);
        }

        struct SqliteStmt
        {
            sqlite3_stmt* stmt{ nullptr };
            ~SqliteStmt()
            {
                if (stmt) sqlite3_finalize(stmt);
            }
            SqliteStmt() = default;
            SqliteStmt(SqliteStmt const&) = delete;
            SqliteStmt& operator=(SqliteStmt const&) = delete;
        };

        bool Prepare(sqlite3* db, char const* sql, SqliteStmt& out, std::string& errorEn)
        {
            int const rc = sqlite3_prepare_v2(db, sql, -1, &out.stmt, nullptr);
            if (rc != SQLITE_OK)
            {
                errorEn = sqlite3_errmsg(db);
                return false;
            }
            return true;
        }

        void BindText(sqlite3_stmt* stmt, int idx, std::string const& s)
        {
            sqlite3_bind_text(stmt, idx, s.c_str(), static_cast<int>(s.size()), SQLITE_TRANSIENT);
        }

        std::string ColText(sqlite3_stmt* stmt, int idx)
        {
            auto const* ptr = reinterpret_cast<char const*>(sqlite3_column_text(stmt, idx));
            int const bytes = sqlite3_column_bytes(stmt, idx);
            if (!ptr || bytes <= 0) return {};
            return std::string(ptr, static_cast<std::size_t>(bytes));
        }
    }

    // ------------------------------------------------------------------
    // Shared Helpers
    // ------------------------------------------------------------------

    std::string UtcTimestampNow()
    {
#ifdef _WIN32
        SYSTEMTIME st{};
        GetSystemTime(&st);
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        return buf;
#else
        return "2026-01-01T00:00:00.000Z";
#endif
    }

    std::string JsonEscape(std::string_view input)
    {
        std::string out;
        out.reserve(input.size() + 8);
        for (unsigned char ch : input)
        {
            switch (ch)
            {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (ch < 0x20)
                {
                    char buf[7]{};
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(ch));
                    out += buf;
                }
                else
                {
                    out.push_back(static_cast<char>(ch));
                }
                break;
            }
        }
        return out;
    }

    std::string JsonQuote(std::string_view input)
    {
        std::string out;
        out.reserve(input.size() + 2);
        out.push_back('"');
        out += JsonEscape(input);
        out.push_back('"');
        return out;
    }

    std::optional<std::string> ComputeJcsSha256(
        std::string_view rawJson,
        std::string* canonicalBytesOut)
    {
        auto const canonical = canonical::Canonicalize(rawJson);
        if (!canonical.ok()) return std::nullopt;
        if (canonicalBytesOut) *canonicalBytesOut = canonical.bytes;
        return Sha256Hex(canonical.bytes);
    }

    // ------------------------------------------------------------------
    // Enum conversions
    // ------------------------------------------------------------------

    char const* DecisionDispositionText(DecisionDisposition d) noexcept
    {
        switch (d)
        {
        case DecisionDisposition::HardLock: return "HARD_LOCK";
        case DecisionDisposition::SoftDecision: return "SOFT_DECISION";
        case DecisionDisposition::Assumption: return "ASSUMPTION";
        case DecisionDisposition::Open: return "OPEN";
        }
        return "OPEN";
    }

    std::optional<DecisionDisposition> ParseDecisionDisposition(std::string_view text) noexcept
    {
        if (text == "HARD_LOCK") return DecisionDisposition::HardLock;
        if (text == "SOFT_DECISION") return DecisionDisposition::SoftDecision;
        if (text == "ASSUMPTION") return DecisionDisposition::Assumption;
        if (text == "OPEN") return DecisionDisposition::Open;
        return std::nullopt;
    }

    char const* RequirementStatusText(RequirementStatus s) noexcept
    {
        switch (s)
        {
        case RequirementStatus::Proposed: return "PROPOSED";
        case RequirementStatus::Approved: return "APPROVED";
        case RequirementStatus::Superseded: return "SUPERSEDED";
        case RequirementStatus::Quarantined: return "QUARANTINED";
        }
        return "PROPOSED";
    }

    std::optional<RequirementStatus> ParseRequirementStatus(std::string_view text) noexcept
    {
        if (text == "PROPOSED") return RequirementStatus::Proposed;
        if (text == "APPROVED") return RequirementStatus::Approved;
        if (text == "SUPERSEDED") return RequirementStatus::Superseded;
        if (text == "QUARANTINED") return RequirementStatus::Quarantined;
        return std::nullopt;
    }

    char const* WorkRequestStatusText(WorkRequestStatus s) noexcept
    {
        switch (s)
        {
        case WorkRequestStatus::Requested: return "REQUESTED";
        case WorkRequestStatus::Validated: return "VALIDATED";
        case WorkRequestStatus::Authorized: return "AUTHORIZED";
        case WorkRequestStatus::Rejected: return "REJECTED";
        case WorkRequestStatus::Blocked: return "BLOCKED";
        case WorkRequestStatus::Completed: return "COMPLETED";
        }
        return "REQUESTED";
    }

    std::optional<WorkRequestStatus> ParseWorkRequestStatus(std::string_view text) noexcept
    {
        if (text == "REQUESTED") return WorkRequestStatus::Requested;
        if (text == "VALIDATED") return WorkRequestStatus::Validated;
        if (text == "AUTHORIZED") return WorkRequestStatus::Authorized;
        if (text == "REJECTED") return WorkRequestStatus::Rejected;
        if (text == "BLOCKED") return WorkRequestStatus::Blocked;
        if (text == "COMPLETED") return WorkRequestStatus::Completed;
        return std::nullopt;
    }

    // ------------------------------------------------------------------
    // InMemoryRequirementDecisionRepository
    // ------------------------------------------------------------------

    bool InMemoryRequirementDecisionRepository::SaveRequirement(RequirementRecord const& record, std::string&)
    {
        std::lock_guard lock(mutex_);
        requirements_[record.requirementId] = record;
        return true;
    }

    std::optional<RequirementRecord> InMemoryRequirementDecisionRepository::GetRequirement(std::string const& requirementId) const
    {
        std::lock_guard lock(mutex_);
        auto it = requirements_.find(requirementId);
        if (it == requirements_.end()) return std::nullopt;
        return it->second;
    }

    std::vector<RequirementRecord> InMemoryRequirementDecisionRepository::ListRequirements(std::string const& projectId) const
    {
        std::lock_guard lock(mutex_);
        std::vector<RequirementRecord> out;
        for (auto const& [id, rec] : requirements_)
        {
            if (rec.projectId == projectId) out.push_back(rec);
        }
        std::sort(out.begin(), out.end(), [](auto const& a, auto const& b) {
            return a.requirementId < b.requirementId;
        });
        return out;
    }

    bool InMemoryRequirementDecisionRepository::SaveDecision(DecisionRecord const& record, std::string& errorEn)
    {
        std::lock_guard lock(mutex_);
        // Historical decision records are append-only once committed.
        if (decisions_.find(record.decisionId) != decisions_.end())
        {
            errorEn = "Decision record already exists and is immutable.";
            return false;
        }
        decisions_[record.decisionId] = record;
        return true;
    }

    std::optional<DecisionRecord> InMemoryRequirementDecisionRepository::GetDecision(std::string const& decisionId) const
    {
        std::lock_guard lock(mutex_);
        auto it = decisions_.find(decisionId);
        if (it == decisions_.end()) return std::nullopt;
        return it->second;
    }

    std::vector<DecisionRecord> InMemoryRequirementDecisionRepository::ListDecisions(std::string const& projectId) const
    {
        std::lock_guard lock(mutex_);
        std::vector<DecisionRecord> out;
        for (auto const& [id, rec] : decisions_)
        {
            if (rec.projectId == projectId) out.push_back(rec);
        }
        std::sort(out.begin(), out.end(), [](auto const& a, auto const& b) {
            if (a.createdAtUtc != b.createdAtUtc) return a.createdAtUtc < b.createdAtUtc;
            return a.decisionId < b.decisionId;
        });
        return out;
    }

    bool InMemoryRequirementDecisionRepository::SetDecisionQuarantine(
        std::string const& decisionId, bool quarantined, std::string const& reasonEn, std::string& errorEn)
    {
        std::lock_guard lock(mutex_);
        auto it = decisions_.find(decisionId);
        if (it == decisions_.end())
        {
            errorEn = "Decision record not found.";
            return false;
        }
        it->second.quarantined = quarantined;
        it->second.quarantineReasonEn = reasonEn;
        return true;
    }

    bool InMemoryRequirementDecisionRepository::SaveValidityAssessment(DecisionValidityAssessment const& assessment, std::string&)
    {
        std::lock_guard lock(mutex_);
        assessments_[assessment.decisionId].push_back(assessment);
        return true;
    }

    std::vector<DecisionValidityAssessment> InMemoryRequirementDecisionRepository::ListValidityAssessments(
        std::string const& decisionId) const
    {
        std::lock_guard lock(mutex_);
        auto it = assessments_.find(decisionId);
        if (it == assessments_.end()) return {};
        return it->second;
    }

    bool InMemoryRequirementDecisionRepository::SaveWorkRequest(WorkRequestRecord const& record, std::string&)
    {
        std::lock_guard lock(mutex_);
        workRequests_[record.workRequestId] = record;
        return true;
    }

    std::optional<WorkRequestRecord> InMemoryRequirementDecisionRepository::GetWorkRequest(std::string const& workRequestId) const
    {
        std::lock_guard lock(mutex_);
        auto it = workRequests_.find(workRequestId);
        if (it == workRequests_.end()) return std::nullopt;
        return it->second;
    }

    std::vector<WorkRequestRecord> InMemoryRequirementDecisionRepository::ListWorkRequests(std::string const& projectId) const
    {
        std::lock_guard lock(mutex_);
        std::vector<WorkRequestRecord> out;
        for (auto const& [id, rec] : workRequests_)
        {
            if (rec.projectId == projectId) out.push_back(rec);
        }
        return out;
    }

    std::optional<std::pair<std::string, std::string>> InMemoryRequirementDecisionRepository::FindIdempotency(
        std::string const& key) const
    {
        std::lock_guard lock(mutex_);
        auto it = idempotency_.find(key);
        if (it == idempotency_.end()) return std::nullopt;
        return it->second;
    }

    bool InMemoryRequirementDecisionRepository::SaveIdempotency(
        std::string const& key, std::string const& payloadDigest, std::string const& resultRecordId, std::string&)
    {
        std::lock_guard lock(mutex_);
        idempotency_.emplace(key, std::make_pair(payloadDigest, resultRecordId));
        return true;
    }

    // ------------------------------------------------------------------
    // SqliteRequirementDecisionRepository
    // ------------------------------------------------------------------

    struct SqliteRequirementDecisionRepository::Impl
    {
        sqlite3* db{ nullptr };
        mutable std::mutex mutex;

        explicit Impl(std::string const& dbPath)
        {
            if (sqlite3_open(dbPath.c_str(), &db) != SQLITE_OK)
            {
                std::string const msg = db ? sqlite3_errmsg(db) : "Failed to open SQLite database.";
                if (db) { sqlite3_close(db); db = nullptr; }
                throw std::runtime_error(msg);
            }
            sqlite3_busy_timeout(db, 5000);
            Exec("PRAGMA journal_mode=WAL;");
            Exec("PRAGMA foreign_keys=ON;");
            Exec(
                "CREATE TABLE IF NOT EXISTS requirements ("
                "  requirement_id TEXT PRIMARY KEY,"
                "  project_id TEXT NOT NULL,"
                "  version INTEGER NOT NULL,"
                "  approved_epoch INTEGER NOT NULL,"
                "  context_digest TEXT NOT NULL,"
                "  source_contribution_id TEXT NOT NULL,"
                "  source_work_request_id TEXT NOT NULL,"
                "  title TEXT NOT NULL,"
                "  statement TEXT NOT NULL,"
                "  acceptance_criteria_json TEXT NOT NULL,"
                "  linked_decision_ids_json TEXT NOT NULL,"
                "  status TEXT NOT NULL,"
                "  predecessor_requirement_id TEXT NOT NULL,"
                "  approval_id TEXT NOT NULL,"
                "  record_digest TEXT NOT NULL,"
                "  created_at_utc TEXT NOT NULL,"
                "  updated_at_utc TEXT NOT NULL"
                ");"
                "CREATE TABLE IF NOT EXISTS decisions ("
                "  decision_id TEXT PRIMARY KEY,"
                "  project_id TEXT NOT NULL,"
                "  decision_point_id TEXT NOT NULL,"
                "  source_round_id TEXT NOT NULL,"
                "  source_outcome TEXT NOT NULL,"
                "  version INTEGER NOT NULL,"
                "  approved_epoch INTEGER NOT NULL,"
                "  context_digest TEXT NOT NULL,"
                "  question TEXT NOT NULL,"
                "  resolution TEXT NOT NULL,"
                "  rationale TEXT NOT NULL,"
                "  alternatives_json TEXT NOT NULL,"
                "  rejected_alternatives_json TEXT NOT NULL,"
                "  residual_risks_json TEXT NOT NULL,"
                "  claim_ids_json TEXT NOT NULL,"
                "  position_ids_json TEXT NOT NULL,"
                "  evidence_ids_json TEXT NOT NULL,"
                "  synthesis_id TEXT NOT NULL,"
                "  synthesis_digest TEXT NOT NULL,"
                "  evaluation_matrix_digest TEXT NOT NULL,"
                "  authority_command_id TEXT NOT NULL,"
                "  user_approval_id TEXT NOT NULL,"
                "  disposition TEXT NOT NULL,"
                "  affected_requirement_ids_json TEXT NOT NULL,"
                "  affected_contract_ids_json TEXT NOT NULL,"
                "  affected_task_ids_json TEXT NOT NULL,"
                "  predecessor_decision_id TEXT NOT NULL,"
                "  quarantined INTEGER NOT NULL,"
                "  quarantine_reason_en TEXT NOT NULL,"
                "  schema_version TEXT NOT NULL,"
                "  record_digest TEXT NOT NULL,"
                "  created_at_utc TEXT NOT NULL"
                ");"
                "CREATE TABLE IF NOT EXISTS decision_validity_assessments ("
                "  assessment_id TEXT PRIMARY KEY,"
                "  project_id TEXT NOT NULL,"
                "  decision_id TEXT NOT NULL,"
                "  evaluated_epoch INTEGER NOT NULL,"
                "  valid INTEGER NOT NULL,"
                "  stale_evidence INTEGER NOT NULL,"
                "  requirement_conflict INTEGER NOT NULL,"
                "  quarantined INTEGER NOT NULL,"
                "  invalidated_evidence_ids_json TEXT NOT NULL,"
                "  affected_task_ids_json TEXT NOT NULL,"
                "  summary_en TEXT NOT NULL,"
                "  assessed_at_utc TEXT NOT NULL"
                ");"
                "CREATE TABLE IF NOT EXISTS work_requests ("
                "  work_request_id TEXT PRIMARY KEY,"
                "  project_id TEXT NOT NULL,"
                "  contribution_id TEXT NOT NULL,"
                "  operation_id TEXT NOT NULL,"
                "  idempotency_key TEXT NOT NULL,"
                "  approved_epoch INTEGER NOT NULL,"
                "  context_digest TEXT NOT NULL,"
                "  normalized_scope TEXT NOT NULL,"
                "  requirement_ids_json TEXT NOT NULL,"
                "  decision_ids_json TEXT NOT NULL,"
                "  status TEXT NOT NULL,"
                "  authorization_command_id TEXT NOT NULL,"
                "  policy_rule_id TEXT NOT NULL,"
                "  block_reason_en TEXT NOT NULL,"
                "  record_digest TEXT NOT NULL,"
                "  created_at_utc TEXT NOT NULL,"
                "  updated_at_utc TEXT NOT NULL"
                ");"
                "CREATE TABLE IF NOT EXISTS rd_idempotency ("
                "  idem_key TEXT PRIMARY KEY,"
                "  payload_digest TEXT NOT NULL,"
                "  result_record_id TEXT NOT NULL"
                ");");
        }

        ~Impl()
        {
            if (db) sqlite3_close(db);
        }

        void Exec(char const* sql)
        {
            char* err = nullptr;
            if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK)
            {
                std::string msg = err ? err : sqlite3_errmsg(db);
                if (err) sqlite3_free(err);
                throw std::runtime_error(msg);
            }
        }

        bool BeginImmediate(std::string& errorEn)
        {
            char* err = nullptr;
            if (sqlite3_exec(db, "BEGIN IMMEDIATE;", nullptr, nullptr, &err) != SQLITE_OK)
            {
                errorEn = err ? err : sqlite3_errmsg(db);
                if (err) sqlite3_free(err);
                return false;
            }
            return true;
        }

        bool Commit(std::string& errorEn)
        {
            char* err = nullptr;
            if (sqlite3_exec(db, "COMMIT;", nullptr, nullptr, &err) != SQLITE_OK)
            {
                errorEn = err ? err : sqlite3_errmsg(db);
                if (err) sqlite3_free(err);
                sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
                return false;
            }
            return true;
        }

        void Rollback() noexcept
        {
            sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
        }
    };

    SqliteRequirementDecisionRepository::SqliteRequirementDecisionRepository(std::string const& dbPath)
        : impl_(std::make_unique<Impl>(dbPath))
    {
    }

    SqliteRequirementDecisionRepository::~SqliteRequirementDecisionRepository() = default;

    bool SqliteRequirementDecisionRepository::SaveRequirement(RequirementRecord const& r, std::string& errorEn)
    {
        std::lock_guard lock(impl_->mutex);
        if (!impl_->BeginImmediate(errorEn)) return false;

        SqliteStmt stmt;
        char const* sql =
            "INSERT INTO requirements ("
            "  requirement_id, project_id, version, approved_epoch, context_digest,"
            "  source_contribution_id, source_work_request_id, title, statement,"
            "  acceptance_criteria_json, linked_decision_ids_json, status,"
            "  predecessor_requirement_id, approval_id, record_digest, created_at_utc, updated_at_utc"
            ") VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17)"
            " ON CONFLICT(requirement_id) DO UPDATE SET"
            "  version=excluded.version, status=excluded.status, approval_id=excluded.approval_id,"
            "  linked_decision_ids_json=excluded.linked_decision_ids_json,"
            "  record_digest=excluded.record_digest, updated_at_utc=excluded.updated_at_utc;";
        if (!Prepare(impl_->db, sql, stmt, errorEn)) { impl_->Rollback(); return false; }

        BindText(stmt.stmt, 1, r.requirementId);
        BindText(stmt.stmt, 2, r.projectId);
        sqlite3_bind_int64(stmt.stmt, 3, static_cast<sqlite3_int64>(r.version));
        sqlite3_bind_int64(stmt.stmt, 4, static_cast<sqlite3_int64>(r.approvedEpoch));
        BindText(stmt.stmt, 5, r.contextDigest);
        BindText(stmt.stmt, 6, r.sourceContributionId);
        BindText(stmt.stmt, 7, r.sourceWorkRequestId);
        BindText(stmt.stmt, 8, r.title);
        BindText(stmt.stmt, 9, r.statement);
        BindText(stmt.stmt, 10, SerializeStringList(r.acceptanceCriteria));
        BindText(stmt.stmt, 11, SerializeStringList(r.linkedDecisionIds));
        BindText(stmt.stmt, 12, RequirementStatusText(r.status));
        BindText(stmt.stmt, 13, r.predecessorRequirementId);
        BindText(stmt.stmt, 14, r.approvalId);
        BindText(stmt.stmt, 15, r.recordDigest);
        BindText(stmt.stmt, 16, r.createdAtUtc);
        BindText(stmt.stmt, 17, r.updatedAtUtc);

        if (sqlite3_step(stmt.stmt) != SQLITE_DONE)
        {
            errorEn = sqlite3_errmsg(impl_->db);
            impl_->Rollback();
            return false;
        }
        return impl_->Commit(errorEn);
    }

    std::optional<RequirementRecord> SqliteRequirementDecisionRepository::GetRequirement(std::string const& requirementId) const
    {
        std::lock_guard lock(impl_->mutex);
        SqliteStmt stmt;
        std::string err;
        char const* sql =
            "SELECT requirement_id, project_id, version, approved_epoch, context_digest,"
            " source_contribution_id, source_work_request_id, title, statement,"
            " acceptance_criteria_json, linked_decision_ids_json, status,"
            " predecessor_requirement_id, approval_id, record_digest, created_at_utc, updated_at_utc"
            " FROM requirements WHERE requirement_id=?1;";
        if (!Prepare(impl_->db, sql, stmt, err)) return std::nullopt;
        BindText(stmt.stmt, 1, requirementId);
        if (sqlite3_step(stmt.stmt) != SQLITE_ROW) return std::nullopt;

        RequirementRecord r;
        r.requirementId = ColText(stmt.stmt, 0);
        r.projectId = ColText(stmt.stmt, 1);
        r.version = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 2));
        r.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 3));
        r.contextDigest = ColText(stmt.stmt, 4);
        r.sourceContributionId = ColText(stmt.stmt, 5);
        r.sourceWorkRequestId = ColText(stmt.stmt, 6);
        r.title = ColText(stmt.stmt, 7);
        r.statement = ColText(stmt.stmt, 8);
        r.acceptanceCriteria = ParseStringList(ColText(stmt.stmt, 9));
        r.linkedDecisionIds = ParseStringList(ColText(stmt.stmt, 10));
        r.status = ParseRequirementStatus(ColText(stmt.stmt, 11)).value_or(RequirementStatus::Proposed);
        r.predecessorRequirementId = ColText(stmt.stmt, 12);
        r.approvalId = ColText(stmt.stmt, 13);
        r.recordDigest = ColText(stmt.stmt, 14);
        r.createdAtUtc = ColText(stmt.stmt, 15);
        r.updatedAtUtc = ColText(stmt.stmt, 16);
        return r;
    }

    std::vector<RequirementRecord> SqliteRequirementDecisionRepository::ListRequirements(std::string const& projectId) const
    {
        std::lock_guard lock(impl_->mutex);
        SqliteStmt stmt;
        std::string err;
        char const* sql =
            "SELECT requirement_id, project_id, version, approved_epoch, context_digest,"
            " source_contribution_id, source_work_request_id, title, statement,"
            " acceptance_criteria_json, linked_decision_ids_json, status,"
            " predecessor_requirement_id, approval_id, record_digest, created_at_utc, updated_at_utc"
            " FROM requirements WHERE project_id=?1 ORDER BY requirement_id ASC;";
        std::vector<RequirementRecord> out;
        if (!Prepare(impl_->db, sql, stmt, err)) return out;
        BindText(stmt.stmt, 1, projectId);
        while (sqlite3_step(stmt.stmt) == SQLITE_ROW)
        {
            RequirementRecord r;
            r.requirementId = ColText(stmt.stmt, 0);
            r.projectId = ColText(stmt.stmt, 1);
            r.version = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 2));
            r.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 3));
            r.contextDigest = ColText(stmt.stmt, 4);
            r.sourceContributionId = ColText(stmt.stmt, 5);
            r.sourceWorkRequestId = ColText(stmt.stmt, 6);
            r.title = ColText(stmt.stmt, 7);
            r.statement = ColText(stmt.stmt, 8);
            r.acceptanceCriteria = ParseStringList(ColText(stmt.stmt, 9));
            r.linkedDecisionIds = ParseStringList(ColText(stmt.stmt, 10));
            r.status = ParseRequirementStatus(ColText(stmt.stmt, 11)).value_or(RequirementStatus::Proposed);
            r.predecessorRequirementId = ColText(stmt.stmt, 12);
            r.approvalId = ColText(stmt.stmt, 13);
            r.recordDigest = ColText(stmt.stmt, 14);
            r.createdAtUtc = ColText(stmt.stmt, 15);
            r.updatedAtUtc = ColText(stmt.stmt, 16);
            out.push_back(std::move(r));
        }
        return out;
    }

    bool SqliteRequirementDecisionRepository::SaveDecision(DecisionRecord const& d, std::string& errorEn)
    {
        std::lock_guard lock(impl_->mutex);
        if (!impl_->BeginImmediate(errorEn)) return false;

        SqliteStmt stmt;
        char const* sql =
            "INSERT INTO decisions ("
            "  decision_id, project_id, decision_point_id, source_round_id, source_outcome,"
            "  version, approved_epoch, context_digest, question, resolution, rationale,"
            "  alternatives_json, rejected_alternatives_json, residual_risks_json,"
            "  claim_ids_json, position_ids_json, evidence_ids_json,"
            "  synthesis_id, synthesis_digest, evaluation_matrix_digest,"
            "  authority_command_id, user_approval_id, disposition,"
            "  affected_requirement_ids_json, affected_contract_ids_json, affected_task_ids_json,"
            "  predecessor_decision_id, quarantined, quarantine_reason_en, schema_version,"
            "  record_digest, created_at_utc"
            ") VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,?19,?20,?21,?22,?23,?24,?25,?26,?27,?28,?29,?30,?31,?32);";
        if (!Prepare(impl_->db, sql, stmt, errorEn)) { impl_->Rollback(); return false; }

        BindText(stmt.stmt, 1, d.decisionId);
        BindText(stmt.stmt, 2, d.projectId);
        BindText(stmt.stmt, 3, d.decisionPointId);
        BindText(stmt.stmt, 4, d.sourceRoundId);
        BindText(stmt.stmt, 5, d.sourceOutcome);
        sqlite3_bind_int64(stmt.stmt, 6, static_cast<sqlite3_int64>(d.version));
        sqlite3_bind_int64(stmt.stmt, 7, static_cast<sqlite3_int64>(d.approvedEpoch));
        BindText(stmt.stmt, 8, d.contextDigest);
        BindText(stmt.stmt, 9, d.question);
        BindText(stmt.stmt, 10, d.resolution);
        BindText(stmt.stmt, 11, d.rationale);
        BindText(stmt.stmt, 12, SerializeStringList(d.alternativesConsidered));
        BindText(stmt.stmt, 13, SerializeStringList(d.rejectedAlternatives));
        BindText(stmt.stmt, 14, SerializeStringList(d.residualRisks));
        BindText(stmt.stmt, 15, SerializeStringList(d.claimIds));
        BindText(stmt.stmt, 16, SerializeStringList(d.positionIds));
        BindText(stmt.stmt, 17, SerializeStringList(d.evidenceIds));
        BindText(stmt.stmt, 18, d.synthesisId);
        BindText(stmt.stmt, 19, d.synthesisDigest);
        BindText(stmt.stmt, 20, d.evaluationMatrixDigest);
        BindText(stmt.stmt, 21, d.authorityCommandId);
        BindText(stmt.stmt, 22, d.userApprovalId);
        BindText(stmt.stmt, 23, DecisionDispositionText(d.disposition));
        BindText(stmt.stmt, 24, SerializeStringList(d.affectedRequirementIds));
        BindText(stmt.stmt, 25, SerializeStringList(d.affectedContractIds));
        BindText(stmt.stmt, 26, SerializeStringList(d.affectedTaskIds));
        BindText(stmt.stmt, 27, d.predecessorDecisionId);
        sqlite3_bind_int(stmt.stmt, 28, d.quarantined ? 1 : 0);
        BindText(stmt.stmt, 29, d.quarantineReasonEn);
        BindText(stmt.stmt, 30, d.schemaVersion);
        BindText(stmt.stmt, 31, d.recordDigest);
        BindText(stmt.stmt, 32, d.createdAtUtc);

        if (sqlite3_step(stmt.stmt) != SQLITE_DONE)
        {
            errorEn = sqlite3_errmsg(impl_->db);
            impl_->Rollback();
            return false;
        }
        return impl_->Commit(errorEn);
    }

    namespace
    {
        DecisionRecord ReadDecisionRow(sqlite3_stmt* stmt)
        {
            DecisionRecord d;
            d.decisionId = ColText(stmt, 0);
            d.projectId = ColText(stmt, 1);
            d.decisionPointId = ColText(stmt, 2);
            d.sourceRoundId = ColText(stmt, 3);
            d.sourceOutcome = ColText(stmt, 4);
            d.version = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 5));
            d.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 6));
            d.contextDigest = ColText(stmt, 7);
            d.question = ColText(stmt, 8);
            d.resolution = ColText(stmt, 9);
            d.rationale = ColText(stmt, 10);
            d.alternativesConsidered = ParseStringList(ColText(stmt, 11));
            d.rejectedAlternatives = ParseStringList(ColText(stmt, 12));
            d.residualRisks = ParseStringList(ColText(stmt, 13));
            d.claimIds = ParseStringList(ColText(stmt, 14));
            d.positionIds = ParseStringList(ColText(stmt, 15));
            d.evidenceIds = ParseStringList(ColText(stmt, 16));
            d.synthesisId = ColText(stmt, 17);
            d.synthesisDigest = ColText(stmt, 18);
            d.evaluationMatrixDigest = ColText(stmt, 19);
            d.authorityCommandId = ColText(stmt, 20);
            d.userApprovalId = ColText(stmt, 21);
            d.disposition = ParseDecisionDisposition(ColText(stmt, 22)).value_or(DecisionDisposition::Open);
            d.affectedRequirementIds = ParseStringList(ColText(stmt, 23));
            d.affectedContractIds = ParseStringList(ColText(stmt, 24));
            d.affectedTaskIds = ParseStringList(ColText(stmt, 25));
            d.predecessorDecisionId = ColText(stmt, 26);
            d.quarantined = sqlite3_column_int(stmt, 27) != 0;
            d.quarantineReasonEn = ColText(stmt, 28);
            d.schemaVersion = ColText(stmt, 29);
            d.recordDigest = ColText(stmt, 30);
            d.createdAtUtc = ColText(stmt, 31);
            return d;
        }
    }

    std::optional<DecisionRecord> SqliteRequirementDecisionRepository::GetDecision(std::string const& decisionId) const
    {
        std::lock_guard lock(impl_->mutex);
        SqliteStmt stmt;
        std::string err;
        char const* sql =
            "SELECT decision_id, project_id, decision_point_id, source_round_id, source_outcome,"
            " version, approved_epoch, context_digest, question, resolution, rationale,"
            " alternatives_json, rejected_alternatives_json, residual_risks_json,"
            " claim_ids_json, position_ids_json, evidence_ids_json,"
            " synthesis_id, synthesis_digest, evaluation_matrix_digest,"
            " authority_command_id, user_approval_id, disposition,"
            " affected_requirement_ids_json, affected_contract_ids_json, affected_task_ids_json,"
            " predecessor_decision_id, quarantined, quarantine_reason_en, schema_version,"
            " record_digest, created_at_utc"
            " FROM decisions WHERE decision_id=?1;";
        if (!Prepare(impl_->db, sql, stmt, err)) return std::nullopt;
        BindText(stmt.stmt, 1, decisionId);
        if (sqlite3_step(stmt.stmt) != SQLITE_ROW) return std::nullopt;
        return ReadDecisionRow(stmt.stmt);
    }

    std::vector<DecisionRecord> SqliteRequirementDecisionRepository::ListDecisions(std::string const& projectId) const
    {
        std::lock_guard lock(impl_->mutex);
        SqliteStmt stmt;
        std::string err;
        char const* sql =
            "SELECT decision_id, project_id, decision_point_id, source_round_id, source_outcome,"
            " version, approved_epoch, context_digest, question, resolution, rationale,"
            " alternatives_json, rejected_alternatives_json, residual_risks_json,"
            " claim_ids_json, position_ids_json, evidence_ids_json,"
            " synthesis_id, synthesis_digest, evaluation_matrix_digest,"
            " authority_command_id, user_approval_id, disposition,"
            " affected_requirement_ids_json, affected_contract_ids_json, affected_task_ids_json,"
            " predecessor_decision_id, quarantined, quarantine_reason_en, schema_version,"
            " record_digest, created_at_utc"
            " FROM decisions WHERE project_id=?1 ORDER BY created_at_utc ASC, decision_id ASC;";
        std::vector<DecisionRecord> out;
        if (!Prepare(impl_->db, sql, stmt, err)) return out;
        BindText(stmt.stmt, 1, projectId);
        while (sqlite3_step(stmt.stmt) == SQLITE_ROW)
        {
            out.push_back(ReadDecisionRow(stmt.stmt));
        }
        return out;
    }

    bool SqliteRequirementDecisionRepository::SetDecisionQuarantine(
        std::string const& decisionId, bool quarantined, std::string const& reasonEn, std::string& errorEn)
    {
        std::lock_guard lock(impl_->mutex);
        if (!impl_->BeginImmediate(errorEn)) return false;
        SqliteStmt stmt;
        char const* sql = "UPDATE decisions SET quarantined=?1, quarantine_reason_en=?2 WHERE decision_id=?3;";
        if (!Prepare(impl_->db, sql, stmt, errorEn)) { impl_->Rollback(); return false; }
        sqlite3_bind_int(stmt.stmt, 1, quarantined ? 1 : 0);
        BindText(stmt.stmt, 2, reasonEn);
        BindText(stmt.stmt, 3, decisionId);
        if (sqlite3_step(stmt.stmt) != SQLITE_DONE)
        {
            errorEn = sqlite3_errmsg(impl_->db);
            impl_->Rollback();
            return false;
        }
        if (sqlite3_changes(impl_->db) == 0)
        {
            errorEn = "Decision record not found.";
            impl_->Rollback();
            return false;
        }
        return impl_->Commit(errorEn);
    }

    bool SqliteRequirementDecisionRepository::SaveValidityAssessment(
        DecisionValidityAssessment const& a, std::string& errorEn)
    {
        std::lock_guard lock(impl_->mutex);
        if (!impl_->BeginImmediate(errorEn)) return false;
        SqliteStmt stmt;
        char const* sql =
            "INSERT INTO decision_validity_assessments ("
            "  assessment_id, project_id, decision_id, evaluated_epoch, valid,"
            "  stale_evidence, requirement_conflict, quarantined,"
            "  invalidated_evidence_ids_json, affected_task_ids_json, summary_en, assessed_at_utc"
            ") VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12);";
        if (!Prepare(impl_->db, sql, stmt, errorEn)) { impl_->Rollback(); return false; }
        BindText(stmt.stmt, 1, a.assessmentId);
        BindText(stmt.stmt, 2, a.projectId);
        BindText(stmt.stmt, 3, a.decisionId);
        sqlite3_bind_int64(stmt.stmt, 4, static_cast<sqlite3_int64>(a.evaluatedEpoch));
        sqlite3_bind_int(stmt.stmt, 5, a.valid ? 1 : 0);
        sqlite3_bind_int(stmt.stmt, 6, a.staleEvidence ? 1 : 0);
        sqlite3_bind_int(stmt.stmt, 7, a.requirementConflict ? 1 : 0);
        sqlite3_bind_int(stmt.stmt, 8, a.quarantined ? 1 : 0);
        BindText(stmt.stmt, 9, SerializeStringList(a.invalidatedEvidenceIds));
        BindText(stmt.stmt, 10, SerializeStringList(a.affectedTaskIds));
        BindText(stmt.stmt, 11, a.summaryEn);
        BindText(stmt.stmt, 12, a.assessedAtUtc);
        if (sqlite3_step(stmt.stmt) != SQLITE_DONE)
        {
            errorEn = sqlite3_errmsg(impl_->db);
            impl_->Rollback();
            return false;
        }
        return impl_->Commit(errorEn);
    }

    std::vector<DecisionValidityAssessment> SqliteRequirementDecisionRepository::ListValidityAssessments(
        std::string const& decisionId) const
    {
        std::lock_guard lock(impl_->mutex);
        SqliteStmt stmt;
        std::string err;
        char const* sql =
            "SELECT assessment_id, project_id, decision_id, evaluated_epoch, valid,"
            " stale_evidence, requirement_conflict, quarantined,"
            " invalidated_evidence_ids_json, affected_task_ids_json, summary_en, assessed_at_utc"
            " FROM decision_validity_assessments WHERE decision_id=?1 ORDER BY assessed_at_utc ASC;";
        std::vector<DecisionValidityAssessment> out;
        if (!Prepare(impl_->db, sql, stmt, err)) return out;
        BindText(stmt.stmt, 1, decisionId);
        while (sqlite3_step(stmt.stmt) == SQLITE_ROW)
        {
            DecisionValidityAssessment a;
            a.assessmentId = ColText(stmt.stmt, 0);
            a.projectId = ColText(stmt.stmt, 1);
            a.decisionId = ColText(stmt.stmt, 2);
            a.evaluatedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 3));
            a.valid = sqlite3_column_int(stmt.stmt, 4) != 0;
            a.staleEvidence = sqlite3_column_int(stmt.stmt, 5) != 0;
            a.requirementConflict = sqlite3_column_int(stmt.stmt, 6) != 0;
            a.quarantined = sqlite3_column_int(stmt.stmt, 7) != 0;
            a.invalidatedEvidenceIds = ParseStringList(ColText(stmt.stmt, 8));
            a.affectedTaskIds = ParseStringList(ColText(stmt.stmt, 9));
            a.summaryEn = ColText(stmt.stmt, 10);
            a.assessedAtUtc = ColText(stmt.stmt, 11);
            out.push_back(std::move(a));
        }
        return out;
    }

    bool SqliteRequirementDecisionRepository::SaveWorkRequest(WorkRequestRecord const& w, std::string& errorEn)
    {
        std::lock_guard lock(impl_->mutex);
        if (!impl_->BeginImmediate(errorEn)) return false;
        SqliteStmt stmt;
        char const* sql =
            "INSERT INTO work_requests ("
            "  work_request_id, project_id, contribution_id, operation_id, idempotency_key,"
            "  approved_epoch, context_digest, normalized_scope, requirement_ids_json,"
            "  decision_ids_json, status, authorization_command_id, policy_rule_id,"
            "  block_reason_en, record_digest, created_at_utc, updated_at_utc"
            ") VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17)"
            " ON CONFLICT(work_request_id) DO UPDATE SET"
            "  status=excluded.status, authorization_command_id=excluded.authorization_command_id,"
            "  policy_rule_id=excluded.policy_rule_id, block_reason_en=excluded.block_reason_en,"
            "  record_digest=excluded.record_digest, updated_at_utc=excluded.updated_at_utc;";
        if (!Prepare(impl_->db, sql, stmt, errorEn)) { impl_->Rollback(); return false; }
        BindText(stmt.stmt, 1, w.workRequestId);
        BindText(stmt.stmt, 2, w.projectId);
        BindText(stmt.stmt, 3, w.contributionId);
        BindText(stmt.stmt, 4, w.operationId);
        BindText(stmt.stmt, 5, w.idempotencyKey);
        sqlite3_bind_int64(stmt.stmt, 6, static_cast<sqlite3_int64>(w.approvedEpoch));
        BindText(stmt.stmt, 7, w.contextDigest);
        BindText(stmt.stmt, 8, w.normalizedScope);
        BindText(stmt.stmt, 9, SerializeStringList(w.requirementIds));
        BindText(stmt.stmt, 10, SerializeStringList(w.decisionIds));
        BindText(stmt.stmt, 11, WorkRequestStatusText(w.status));
        BindText(stmt.stmt, 12, w.authorizationCommandId);
        BindText(stmt.stmt, 13, w.policyRuleId);
        BindText(stmt.stmt, 14, w.blockReasonEn);
        BindText(stmt.stmt, 15, w.recordDigest);
        BindText(stmt.stmt, 16, w.createdAtUtc);
        BindText(stmt.stmt, 17, w.updatedAtUtc);
        if (sqlite3_step(stmt.stmt) != SQLITE_DONE)
        {
            errorEn = sqlite3_errmsg(impl_->db);
            impl_->Rollback();
            return false;
        }
        return impl_->Commit(errorEn);
    }

    std::optional<WorkRequestRecord> SqliteRequirementDecisionRepository::GetWorkRequest(std::string const& workRequestId) const
    {
        std::lock_guard lock(impl_->mutex);
        SqliteStmt stmt;
        std::string err;
        char const* sql =
            "SELECT work_request_id, project_id, contribution_id, operation_id, idempotency_key,"
            " approved_epoch, context_digest, normalized_scope, requirement_ids_json,"
            " decision_ids_json, status, authorization_command_id, policy_rule_id,"
            " block_reason_en, record_digest, created_at_utc, updated_at_utc"
            " FROM work_requests WHERE work_request_id=?1;";
        if (!Prepare(impl_->db, sql, stmt, err)) return std::nullopt;
        BindText(stmt.stmt, 1, workRequestId);
        if (sqlite3_step(stmt.stmt) != SQLITE_ROW) return std::nullopt;
        WorkRequestRecord w;
        w.workRequestId = ColText(stmt.stmt, 0);
        w.projectId = ColText(stmt.stmt, 1);
        w.contributionId = ColText(stmt.stmt, 2);
        w.operationId = ColText(stmt.stmt, 3);
        w.idempotencyKey = ColText(stmt.stmt, 4);
        w.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 5));
        w.contextDigest = ColText(stmt.stmt, 6);
        w.normalizedScope = ColText(stmt.stmt, 7);
        w.requirementIds = ParseStringList(ColText(stmt.stmt, 8));
        w.decisionIds = ParseStringList(ColText(stmt.stmt, 9));
        w.status = ParseWorkRequestStatus(ColText(stmt.stmt, 10)).value_or(WorkRequestStatus::Requested);
        w.authorizationCommandId = ColText(stmt.stmt, 11);
        w.policyRuleId = ColText(stmt.stmt, 12);
        w.blockReasonEn = ColText(stmt.stmt, 13);
        w.recordDigest = ColText(stmt.stmt, 14);
        w.createdAtUtc = ColText(stmt.stmt, 15);
        w.updatedAtUtc = ColText(stmt.stmt, 16);
        return w;
    }

    std::vector<WorkRequestRecord> SqliteRequirementDecisionRepository::ListWorkRequests(std::string const& projectId) const
    {
        std::lock_guard lock(impl_->mutex);
        SqliteStmt stmt;
        std::string err;
        char const* sql =
            "SELECT work_request_id, project_id, contribution_id, operation_id, idempotency_key,"
            " approved_epoch, context_digest, normalized_scope, requirement_ids_json,"
            " decision_ids_json, status, authorization_command_id, policy_rule_id,"
            " block_reason_en, record_digest, created_at_utc, updated_at_utc"
            " FROM work_requests WHERE project_id=?1 ORDER BY created_at_utc ASC;";
        std::vector<WorkRequestRecord> out;
        if (!Prepare(impl_->db, sql, stmt, err)) return out;
        BindText(stmt.stmt, 1, projectId);
        while (sqlite3_step(stmt.stmt) == SQLITE_ROW)
        {
            WorkRequestRecord w;
            w.workRequestId = ColText(stmt.stmt, 0);
            w.projectId = ColText(stmt.stmt, 1);
            w.contributionId = ColText(stmt.stmt, 2);
            w.operationId = ColText(stmt.stmt, 3);
            w.idempotencyKey = ColText(stmt.stmt, 4);
            w.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 5));
            w.contextDigest = ColText(stmt.stmt, 6);
            w.normalizedScope = ColText(stmt.stmt, 7);
            w.requirementIds = ParseStringList(ColText(stmt.stmt, 8));
            w.decisionIds = ParseStringList(ColText(stmt.stmt, 9));
            w.status = ParseWorkRequestStatus(ColText(stmt.stmt, 10)).value_or(WorkRequestStatus::Requested);
            w.authorizationCommandId = ColText(stmt.stmt, 11);
            w.policyRuleId = ColText(stmt.stmt, 12);
            w.blockReasonEn = ColText(stmt.stmt, 13);
            w.recordDigest = ColText(stmt.stmt, 14);
            w.createdAtUtc = ColText(stmt.stmt, 15);
            w.updatedAtUtc = ColText(stmt.stmt, 16);
            out.push_back(std::move(w));
        }
        return out;
    }

    std::optional<std::pair<std::string, std::string>> SqliteRequirementDecisionRepository::FindIdempotency(
        std::string const& key) const
    {
        std::lock_guard lock(impl_->mutex);
        SqliteStmt stmt;
        std::string err;
        char const* sql = "SELECT payload_digest, result_record_id FROM rd_idempotency WHERE idem_key=?1;";
        if (!Prepare(impl_->db, sql, stmt, err)) return std::nullopt;
        BindText(stmt.stmt, 1, key);
        if (sqlite3_step(stmt.stmt) != SQLITE_ROW) return std::nullopt;
        return std::make_pair(ColText(stmt.stmt, 0), ColText(stmt.stmt, 1));
    }

    bool SqliteRequirementDecisionRepository::SaveIdempotency(
        std::string const& key, std::string const& payloadDigest, std::string const& resultRecordId, std::string& errorEn)
    {
        std::lock_guard lock(impl_->mutex);
        if (!impl_->BeginImmediate(errorEn)) return false;
        SqliteStmt stmt;
        char const* sql = "INSERT OR IGNORE INTO rd_idempotency (idem_key, payload_digest, result_record_id) VALUES (?1,?2,?3);";
        if (!Prepare(impl_->db, sql, stmt, errorEn)) { impl_->Rollback(); return false; }
        BindText(stmt.stmt, 1, key);
        BindText(stmt.stmt, 2, payloadDigest);
        BindText(stmt.stmt, 3, resultRecordId);
        if (sqlite3_step(stmt.stmt) != SQLITE_DONE)
        {
            errorEn = sqlite3_errmsg(impl_->db);
            impl_->Rollback();
            return false;
        }
        return impl_->Commit(errorEn);
    }

    // ------------------------------------------------------------------
    // RequirementDecisionService
    // ------------------------------------------------------------------

    RequirementDecisionService::RequirementDecisionService(IRequirementDecisionRepository& repository)
        : repo_(repository)
    {
    }

    bool RequirementDecisionService::ValidateApprovalProof(
        UserApprovalProof const& approval,
        std::string const& expectedProjectId,
        std::uint64_t expectedEpoch,
        std::string const& expectedTargetId,
        std::string& errorCodeOut,
        std::string& messageEnOut)
    {
        if (approval.approvalId.empty() || approval.commandId.empty() || approval.operationId.empty())
        {
            errorCodeOut = "AUTHORITY_MISSING";
            messageEnOut = "Explicit user approval proof requires approval, command, and operation identities.";
            return false;
        }
        if (approval.revoked)
        {
            errorCodeOut = "AUTHORITY_REVOKED";
            messageEnOut = "User approval proof has been revoked.";
            return false;
        }
        if (approval.projectId != expectedProjectId)
        {
            errorCodeOut = "PROJECT_MISMATCH";
            messageEnOut = "User approval proof does not match the target project.";
            return false;
        }
        if (approval.approvedEpoch != expectedEpoch)
        {
            errorCodeOut = "EPOCH_MISMATCH";
            messageEnOut = "User approval proof is bound to a different project epoch.";
            return false;
        }
        if (!expectedTargetId.empty() && approval.targetRecordId != expectedTargetId)
        {
            errorCodeOut = "AUTHORITY_MISSING";
            messageEnOut = "User approval proof does not name the exact target record.";
            return false;
        }
        if (!approval.expiresAtUtc.empty() && approval.expiresAtUtc <= UtcTimestampNow())
        {
            errorCodeOut = "AUTHORITY_STALE";
            messageEnOut = "User approval proof has expired.";
            return false;
        }
        return true;
    }

    std::optional<std::string> RequirementDecisionService::ComputeRequirementDigest(RequirementRecord const& r)
    {
        std::ostringstream os;
        os << "{"
           << "\"project_id\":" << JsonQuote(r.projectId) << ","
           << "\"version\":\"" << r.version << "\","
           << "\"approved_epoch\":\"" << r.approvedEpoch << "\","
           << "\"context_digest\":" << JsonQuote(r.contextDigest) << ","
           << "\"source_contribution_id\":" << JsonQuote(r.sourceContributionId) << ","
           << "\"title\":" << JsonQuote(r.title) << ","
           << "\"statement\":" << JsonQuote(r.statement) << ","
           << "\"acceptance_criteria\":" << SortedUniqueJsonArray(r.acceptanceCriteria) << ","
           << "\"status\":" << JsonQuote(RequirementStatusText(r.status)) << ","
           << "\"predecessor_requirement_id\":" << JsonQuote(r.predecessorRequirementId)
           << "}";
        return ComputeJcsSha256(os.str());
    }

    std::optional<std::string> RequirementDecisionService::ComputeDecisionDigest(DecisionRecord const& d)
    {
        std::ostringstream os;
        os << "{"
           << "\"schema_version\":" << JsonQuote(d.schemaVersion) << ","
           << "\"project_id\":" << JsonQuote(d.projectId) << ","
           << "\"decision_point_id\":" << JsonQuote(d.decisionPointId) << ","
           << "\"source_round_id\":" << JsonQuote(d.sourceRoundId) << ","
           << "\"source_outcome\":" << JsonQuote(d.sourceOutcome) << ","
           << "\"version\":\"" << d.version << "\","
           << "\"approved_epoch\":\"" << d.approvedEpoch << "\","
           << "\"context_digest\":" << JsonQuote(d.contextDigest) << ","
           << "\"question\":" << JsonQuote(d.question) << ","
           << "\"resolution\":" << JsonQuote(d.resolution) << ","
           << "\"rationale\":" << JsonQuote(d.rationale) << ","
           << "\"claim_ids\":" << SortedUniqueJsonArray(d.claimIds) << ","
           << "\"position_ids\":" << SortedUniqueJsonArray(d.positionIds) << ","
           << "\"evidence_ids\":" << SortedUniqueJsonArray(d.evidenceIds) << ","
           << "\"synthesis_id\":" << JsonQuote(d.synthesisId) << ","
           << "\"synthesis_digest\":" << JsonQuote(d.synthesisDigest) << ","
           << "\"evaluation_matrix_digest\":" << JsonQuote(d.evaluationMatrixDigest) << ","
           << "\"disposition\":" << JsonQuote(DecisionDispositionText(d.disposition)) << ","
           << "\"affected_requirement_ids\":" << SortedUniqueJsonArray(d.affectedRequirementIds) << ","
           << "\"affected_contract_ids\":" << SortedUniqueJsonArray(d.affectedContractIds) << ","
           << "\"affected_task_ids\":" << SortedUniqueJsonArray(d.affectedTaskIds) << ","
           << "\"predecessor_decision_id\":" << JsonQuote(d.predecessorDecisionId)
           << "}";
        return ComputeJcsSha256(os.str());
    }

    std::optional<std::string> RequirementDecisionService::ComputeWorkRequestDigest(WorkRequestRecord const& w)
    {
        std::ostringstream os;
        os << "{"
           << "\"project_id\":" << JsonQuote(w.projectId) << ","
           << "\"contribution_id\":" << JsonQuote(w.contributionId) << ","
           << "\"operation_id\":" << JsonQuote(w.operationId) << ","
           << "\"approved_epoch\":\"" << w.approvedEpoch << "\","
           << "\"context_digest\":" << JsonQuote(w.contextDigest) << ","
           << "\"normalized_scope\":" << JsonQuote(w.normalizedScope) << ","
           << "\"requirement_ids\":" << SortedUniqueJsonArray(w.requirementIds) << ","
           << "\"decision_ids\":" << SortedUniqueJsonArray(w.decisionIds) << ","
           << "\"status\":" << JsonQuote(WorkRequestStatusText(w.status))
           << "}";
        return ComputeJcsSha256(os.str());
    }

    bool RequirementDecisionService::IsDecisionSuperseded(std::string const& projectId, std::string const& decisionId) const
    {
        auto const all = repo_.ListDecisions(projectId);
        for (auto const& d : all)
        {
            if (d.predecessorDecisionId == decisionId) return true;
        }
        return false;
    }

    ServiceResult<RequirementRecord> RequirementDecisionService::ProposeRequirement(
        std::string const& projectId,
        std::uint64_t approvedEpoch,
        std::string const& contextDigest,
        std::string const& sourceContributionId,
        std::string const& sourceWorkRequestId,
        std::string const& title,
        std::string const& statement,
        std::vector<std::string> const& acceptanceCriteria,
        std::string const& idempotencyKey)
    {
        std::lock_guard lock(mutex_);
        ServiceResult<RequirementRecord> res;
        if (projectId.empty() || sourceContributionId.empty() || title.empty() || statement.empty() || contextDigest.empty())
        {
            res.errorCode = "SCHEMA_INVALID";
            res.messageEn = "Requirement proposal requires project, context digest, source contribution, title, and statement.";
            return res;
        }

        RequirementRecord rec;
        rec.requirementId = NewUuid();
        rec.projectId = projectId;
        rec.version = 1;
        rec.approvedEpoch = approvedEpoch;
        rec.contextDigest = contextDigest;
        rec.sourceContributionId = sourceContributionId;
        rec.sourceWorkRequestId = sourceWorkRequestId;
        rec.title = title;
        rec.statement = statement;
        rec.acceptanceCriteria = acceptanceCriteria;
        rec.status = RequirementStatus::Proposed;
        rec.createdAtUtc = UtcTimestampNow();
        rec.updatedAtUtc = rec.createdAtUtc;

        auto const digestOpt = ComputeRequirementDigest(rec);
        if (!digestOpt)
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = "Failed to compute canonical digest for proposed requirement.";
            return res;
        }
        rec.recordDigest = *digestOpt;

        if (!idempotencyKey.empty())
        {
            if (auto prior = repo_.FindIdempotency("req_propose:" + idempotencyKey))
            {
                if (prior->first != rec.recordDigest)
                {
                    res.errorCode = "IDEMPOTENCY_CONFLICT";
                    res.messageEn = "Idempotency key reused with a different requirement payload.";
                    return res;
                }
                res.ok = true;
                res.duplicate = true;
                res.value = repo_.GetRequirement(prior->second);
                res.messageEn = "Duplicate requirement proposal reconciled to existing record.";
                return res;
            }
        }

        std::string err;
        if (!repo_.SaveRequirement(rec, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        if (!idempotencyKey.empty())
        {
            repo_.SaveIdempotency("req_propose:" + idempotencyKey, rec.recordDigest, rec.requirementId, err);
        }

        res.ok = true;
        res.value = rec;
        res.messageEn = "Requirement proposal recorded.";
        return res;
    }

    ServiceResult<RequirementRecord> RequirementDecisionService::ApproveRequirement(
        std::string const& projectId,
        std::string const& requirementId,
        std::uint64_t expectedEpoch,
        UserApprovalProof const& approval,
        PolicyCheckResult const& policyCheck,
        std::string const& idempotencyKey)
    {
        std::lock_guard lock(mutex_);
        ServiceResult<RequirementRecord> res;

        auto existing = repo_.GetRequirement(requirementId);
        if (!existing)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Target requirement record does not exist.";
            return res;
        }
        if (existing->projectId != projectId)
        {
            res.errorCode = "PROJECT_MISMATCH";
            res.messageEn = "Requirement belongs to a different project.";
            return res;
        }
        if (existing->approvedEpoch != expectedEpoch)
        {
            res.errorCode = "EPOCH_MISMATCH";
            res.messageEn = "Requirement was proposed under a stale project epoch.";
            return res;
        }
        if (existing->acceptanceCriteria.empty())
        {
            res.errorCode = "EVIDENCE_INADEQUATE";
            res.messageEn = "Approved requirements must carry at least one acceptance criterion.";
            return res;
        }
        if (policyCheck.verdict != PolicyVerdict::Permitted)
        {
            res.errorCode = "POLICY_DENIED";
            res.messageEn = policyCheck.denyReasonEn.empty()
                ? "Policy denied requirement approval."
                : policyCheck.denyReasonEn;
            return res;
        }
        if (!ValidateApprovalProof(approval, projectId, expectedEpoch, requirementId, res.errorCode, res.messageEn))
        {
            return res;
        }

        std::string const payloadKeyInput = "{\"requirement_id\":" + JsonQuote(requirementId)
            + ",\"approval_id\":" + JsonQuote(approval.approvalId)
            + ",\"epoch\":\"" + std::to_string(expectedEpoch) + "\"}";
        auto const idemDigest = ComputeJcsSha256(payloadKeyInput);
        if (!idemDigest)
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = "Failed to canonicalize requirement approval payload.";
            return res;
        }

        if (!idempotencyKey.empty())
        {
            if (auto prior = repo_.FindIdempotency("req_approve:" + idempotencyKey))
            {
                if (prior->first != *idemDigest)
                {
                    res.errorCode = "IDEMPOTENCY_CONFLICT";
                    res.messageEn = "Idempotency key reused with a different requirement approval payload.";
                    return res;
                }
                res.ok = true;
                res.duplicate = true;
                res.value = repo_.GetRequirement(prior->second);
                res.messageEn = "Duplicate requirement approval reconciled.";
                return res;
            }
        }

        RequirementRecord updated = *existing;
        updated.status = RequirementStatus::Approved;
        updated.approvalId = approval.approvalId;
        updated.version = existing->version + 1;
        updated.updatedAtUtc = UtcTimestampNow();
        auto const digestOpt = ComputeRequirementDigest(updated);
        if (!digestOpt)
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = "Failed to compute canonical digest for approved requirement.";
            return res;
        }
        updated.recordDigest = *digestOpt;

        std::string err;
        if (!repo_.SaveRequirement(updated, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        if (!idempotencyKey.empty())
        {
            repo_.SaveIdempotency("req_approve:" + idempotencyKey, *idemDigest, updated.requirementId, err);
        }

        res.ok = true;
        res.value = updated;
        res.messageEn = "Requirement approved.";
        return res;
    }

    ServiceResult<DecisionRecord> RequirementDecisionService::CommitDecisionFromCouncilCandidate(
        CandidateDecisionOutcome const& candidate,
        DecisionDisposition disposition,
        std::optional<UserApprovalProof> const& approval,
        PolicyCheckResult const& policyCheck,
        std::string const& commandId,
        std::string const& idempotencyKey,
        std::string const& predecessorDecisionId)
    {
        std::lock_guard lock(mutex_);
        ServiceResult<DecisionRecord> res;

        if (candidate.projectId.empty() || candidate.decisionPointId.empty() || candidate.roundId.empty() ||
            candidate.contextDigest.empty() || commandId.empty())
        {
            res.errorCode = "SCHEMA_INVALID";
            res.messageEn = "Decision commit requires project, decision point, round, context digest, and command ID.";
            return res;
        }

        bool const isBinding = (disposition == DecisionDisposition::HardLock ||
                                disposition == DecisionDisposition::SoftDecision);

        if (isBinding)
        {
            if (candidate.externalOutcome != "SYNTHESIZED" && candidate.externalOutcome != "CONVERGED")
            {
                res.errorCode = "PRECONDITION_FAILED";
                res.messageEn = "Binding decision requires a SYNTHESIZED or CONVERGED FULL council outcome.";
                return res;
            }
            if (!candidate.allPositiveGatesPassed || !candidate.evidenceAdequate ||
                candidate.hasUnresolvedFact || candidate.hasUnresolvedUserChoice)
            {
                res.errorCode = "EVIDENCE_INADEQUATE";
                res.messageEn = "Cannot bind decision while evidence is inadequate or unresolved facts/choices remain.";
                return res;
            }
            if (candidate.evidenceIds.empty())
            {
                res.errorCode = "EVIDENCE_INADEQUATE";
                res.messageEn = "Binding decision requires linked evidence references.";
                return res;
            }
            if (candidate.chosenResolution.empty())
            {
                res.errorCode = "SCHEMA_INVALID";
                res.messageEn = "Binding decision requires a non-empty chosen resolution.";
                return res;
            }
            if (!approval.has_value())
            {
                res.errorCode = "AUTHORITY_MISSING";
                res.messageEn = "Binding decision requires an explicit user approval proof.";
                return res;
            }
            if (!ValidateApprovalProof(*approval, candidate.projectId, candidate.approvedEpoch,
                    candidate.decisionPointId, res.errorCode, res.messageEn))
            {
                return res;
            }
            if (policyCheck.verdict != PolicyVerdict::Permitted)
            {
                res.errorCode = "POLICY_DENIED";
                res.messageEn = policyCheck.denyReasonEn.empty()
                    ? "Policy denied binding decision commit."
                    : policyCheck.denyReasonEn;
                return res;
            }

            // A SOFT_DECISION never overrides an active non-quarantined HARD_LOCK.
            if (disposition == DecisionDisposition::SoftDecision)
            {
                auto const existingDecisions = repo_.ListDecisions(candidate.projectId);
                std::unordered_set<std::string> candidateReqs(
                    candidate.affectedRequirementIds.begin(), candidate.affectedRequirementIds.end());
                for (auto const& prior : existingDecisions)
                {
                    if (prior.disposition != DecisionDisposition::HardLock || prior.quarantined) continue;
                    if (IsDecisionSuperseded(candidate.projectId, prior.decisionId)) continue;
                    if (prior.decisionId == predecessorDecisionId)
                    {
                        res.errorCode = "HARD_LOCK_CONFLICT";
                        res.messageEn = "SOFT_DECISION cannot downgrade an active non-quarantined HARD_LOCK (" + prior.decisionId + ").";
                        return res;
                    }

                    bool overlaps = (!candidate.question.empty() && prior.question == candidate.question);
                    if (!overlaps)
                    {
                        for (auto const& rId : prior.affectedRequirementIds)
                        {
                            if (candidateReqs.count(rId)) { overlaps = true; break; }
                        }
                    }
                    if (overlaps)
                    {
                        res.errorCode = "HARD_LOCK_CONFLICT";
                        res.messageEn = "SOFT_DECISION cannot override an active HARD_LOCK (" + prior.decisionId + ").";
                        return res;
                    }
                }
            }
        }

        DecisionRecord rec;
        rec.decisionId = NewUuid();
        rec.projectId = candidate.projectId;
        rec.decisionPointId = candidate.decisionPointId;
        rec.sourceRoundId = candidate.roundId;
        rec.sourceOutcome = candidate.externalOutcome;
        rec.version = 1;
        if (!predecessorDecisionId.empty())
        {
            auto pred = repo_.GetDecision(predecessorDecisionId);
            if (!pred || pred->projectId != candidate.projectId)
            {
                res.errorCode = "PRECONDITION_FAILED";
                res.messageEn = "Predecessor decision not found in the same project.";
                return res;
            }
            rec.version = pred->version + 1;
        }
        rec.approvedEpoch = candidate.approvedEpoch;
        rec.contextDigest = candidate.contextDigest;
        rec.question = candidate.question;
        rec.resolution = isBinding ? candidate.chosenResolution : "UNRESOLVED";
        rec.rationale = candidate.rationale;
        rec.alternativesConsidered = candidate.optionIds;
        rec.rejectedAlternatives = candidate.rejectedOptionIds;
        rec.residualRisks = candidate.residualRisks;
        rec.claimIds = candidate.claimIds;
        rec.positionIds = candidate.positionIds;
        rec.evidenceIds = candidate.evidenceIds;
        rec.synthesisId = candidate.synthesisId;
        rec.synthesisDigest = candidate.synthesisDigest;
        rec.evaluationMatrixDigest = candidate.alternativeMatrixDigest;
        rec.authorityCommandId = commandId;
        rec.userApprovalId = approval.has_value() ? approval->approvalId : "";
        rec.disposition = disposition;
        rec.affectedRequirementIds = candidate.affectedRequirementIds;
        rec.affectedContractIds = candidate.affectedContractIds;
        rec.affectedTaskIds = candidate.affectedTaskIds;
        rec.predecessorDecisionId = predecessorDecisionId;
        rec.createdAtUtc = UtcTimestampNow();

        auto const digestOpt = ComputeDecisionDigest(rec);
        if (!digestOpt)
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = "Failed to compute canonical digest for decision record.";
            return res;
        }
        rec.recordDigest = *digestOpt;

        if (!idempotencyKey.empty())
        {
            if (auto prior = repo_.FindIdempotency("decision_commit:" + idempotencyKey))
            {
                if (prior->first != rec.recordDigest)
                {
                    res.errorCode = "IDEMPOTENCY_CONFLICT";
                    res.messageEn = "Idempotency key reused with a different decision payload.";
                    return res;
                }
                res.ok = true;
                res.duplicate = true;
                res.value = repo_.GetDecision(prior->second);
                res.messageEn = "Duplicate decision commit reconciled to existing record.";
                return res;
            }
        }

        std::string err;
        if (!repo_.SaveDecision(rec, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        if (!idempotencyKey.empty())
        {
            repo_.SaveIdempotency("decision_commit:" + idempotencyKey, rec.recordDigest, rec.decisionId, err);
        }

        res.ok = true;
        res.value = rec;
        res.messageEn = isBinding
            ? "Binding decision committed."
            : "Non-binding disposition recorded; positive execution gates remain blocked.";
        return res;
    }

    ServiceResult<DecisionRecord> RequirementDecisionService::SupersedeDecision(
        std::string const& predecessorDecisionId,
        CandidateDecisionOutcome const& successorCandidate,
        DecisionDisposition newDisposition,
        UserApprovalProof const& approval,
        PolicyCheckResult const& policyCheck,
        std::string const& commandId,
        std::string const& idempotencyKey)
    {
        if (predecessorDecisionId.empty())
        {
            ServiceResult<DecisionRecord> res;
            res.errorCode = "SCHEMA_INVALID";
            res.messageEn = "Supersession requires a predecessor decision ID.";
            return res;
        }
        return CommitDecisionFromCouncilCandidate(
            successorCandidate, newDisposition, approval, policyCheck,
            commandId, idempotencyKey, predecessorDecisionId);
    }

    ServiceResult<DecisionValidityAssessment> RequirementDecisionService::AssessDecisionValidity(
        std::string const& projectId,
        std::string const& decisionId,
        std::uint64_t currentEpoch,
        std::vector<std::string> const& staleEvidenceIds,
        std::vector<std::string> const& conflictingRequirementIds)
    {
        std::lock_guard lock(mutex_);
        ServiceResult<DecisionValidityAssessment> res;

        auto decision = repo_.GetDecision(decisionId);
        if (!decision)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "Decision record not found.";
            return res;
        }
        if (decision->projectId != projectId)
        {
            res.errorCode = "PROJECT_MISMATCH";
            res.messageEn = "Decision belongs to another project.";
            return res;
        }

        std::unordered_set<std::string> staleSet(staleEvidenceIds.begin(), staleEvidenceIds.end());
        std::unordered_set<std::string> conflictSet(conflictingRequirementIds.begin(), conflictingRequirementIds.end());

        std::vector<std::string> invalidated;
        for (auto const& evId : decision->evidenceIds)
        {
            if (staleSet.count(evId)) invalidated.push_back(evId);
        }

        bool reqConflict = false;
        for (auto const& rId : decision->affectedRequirementIds)
        {
            if (conflictSet.count(rId)) { reqConflict = true; break; }
        }

        bool const epochDrift = (decision->approvedEpoch != currentEpoch);
        bool const shouldQuarantine = !invalidated.empty() || reqConflict || epochDrift;

        DecisionValidityAssessment a;
        a.assessmentId = NewUuid();
        a.projectId = projectId;
        a.decisionId = decisionId;
        a.evaluatedEpoch = currentEpoch;
        a.staleEvidence = !invalidated.empty();
        a.requirementConflict = reqConflict;
        a.quarantined = shouldQuarantine;
        a.valid = !shouldQuarantine &&
                  (decision->disposition == DecisionDisposition::HardLock ||
                   decision->disposition == DecisionDisposition::SoftDecision);
        a.invalidatedEvidenceIds = std::move(invalidated);
        a.affectedTaskIds = decision->affectedTaskIds;
        a.assessedAtUtc = UtcTimestampNow();
        a.summaryEn = shouldQuarantine
            ? "Decision quarantined due to stale evidence, epoch drift, or conflicting requirement scope; authorized reopening required."
            : "Decision validity confirmed for current epoch and evidence.";

        std::string err;
        if (!repo_.SaveValidityAssessment(a, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        if (shouldQuarantine)
        {
            if (!repo_.SetDecisionQuarantine(decisionId, true, a.summaryEn, err))
            {
                res.errorCode = "INTERNAL_ERROR";
                res.messageEn = err;
                return res;
            }
        }

        res.ok = true;
        res.value = std::move(a);
        res.messageEn = res.value->summaryEn;
        return res;
    }

    ServiceResult<WorkRequestRecord> RequirementDecisionService::CreateWorkRequest(
        std::string const& projectId,
        std::string const& contributionId,
        std::string const& operationId,
        std::uint64_t approvedEpoch,
        std::string const& contextDigest,
        std::string const& normalizedScope,
        std::vector<std::string> const& requirementIds,
        std::vector<std::string> const& decisionIds,
        std::string const& idempotencyKey)
    {
        std::lock_guard lock(mutex_);
        ServiceResult<WorkRequestRecord> res;

        if (projectId.empty() || contributionId.empty() || operationId.empty() ||
            contextDigest.empty() || normalizedScope.empty())
        {
            res.errorCode = "SCHEMA_INVALID";
            res.messageEn = "WorkRequest requires project, contribution, operation, context digest, and scope.";
            return res;
        }

        WorkRequestRecord rec;
        rec.workRequestId = NewUuid();
        rec.projectId = projectId;
        rec.contributionId = contributionId;
        rec.operationId = operationId;
        rec.idempotencyKey = idempotencyKey;
        rec.approvedEpoch = approvedEpoch;
        rec.contextDigest = contextDigest;
        rec.normalizedScope = normalizedScope;
        rec.requirementIds = requirementIds;
        rec.decisionIds = decisionIds;
        rec.status = WorkRequestStatus::Requested;
        rec.createdAtUtc = UtcTimestampNow();
        rec.updatedAtUtc = rec.createdAtUtc;

        auto const digestOpt = ComputeWorkRequestDigest(rec);
        if (!digestOpt)
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = "Failed to compute WorkRequest canonical digest.";
            return res;
        }
        rec.recordDigest = *digestOpt;

        if (!idempotencyKey.empty())
        {
            if (auto prior = repo_.FindIdempotency("work_req:" + idempotencyKey))
            {
                if (prior->first != rec.recordDigest)
                {
                    res.errorCode = "IDEMPOTENCY_CONFLICT";
                    res.messageEn = "Idempotency key reused with different WorkRequest payload.";
                    return res;
                }
                res.ok = true;
                res.duplicate = true;
                res.value = repo_.GetWorkRequest(prior->second);
                res.messageEn = "Duplicate WorkRequest reconciled.";
                return res;
            }
        }

        std::string err;
        if (!repo_.SaveWorkRequest(rec, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        if (!idempotencyKey.empty())
        {
            repo_.SaveIdempotency("work_req:" + idempotencyKey, rec.recordDigest, rec.workRequestId, err);
        }

        res.ok = true;
        res.value = std::move(rec);
        res.messageEn = "WorkRequest created.";
        return res;
    }

    ExecutionGateResult RequirementDecisionService::EvaluateExecutionGate(
        std::string const& projectId,
        std::uint64_t expectedEpoch,
        std::vector<std::string> const& requirementIds,
        std::vector<std::string> const& decisionIds,
        bool requireAtLeastOneBindingDecision) const
    {
        ExecutionGateResult gate;

        if (requirementIds.empty())
        {
            gate.errorCode = "AUTHORITY_MISSING";
            gate.reasonEn = "Execution gate requires at least one approved requirement.";
            return gate;
        }

        for (auto const& reqId : requirementIds)
        {
            auto req = repo_.GetRequirement(reqId);
            if (!req)
            {
                gate.blockingRequirementIds.push_back(reqId);
                gate.errorCode = "AUTHORITY_MISSING";
                gate.reasonEn = "Referenced requirement does not exist.";
                continue;
            }
            if (req->projectId != projectId || req->approvedEpoch != expectedEpoch)
            {
                gate.blockingRequirementIds.push_back(reqId);
                gate.errorCode = "EPOCH_MISMATCH";
                gate.reasonEn = "Referenced requirement does not match project or current epoch.";
                continue;
            }
            if (req->status != RequirementStatus::Approved)
            {
                gate.blockingRequirementIds.push_back(reqId);
                gate.errorCode = "AUTHORITY_MISSING";
                gate.reasonEn = "Referenced requirement is not in APPROVED status.";
            }
        }

        if (!gate.blockingRequirementIds.empty()) return gate;

        if (requireAtLeastOneBindingDecision && decisionIds.empty())
        {
            gate.errorCode = "AUTHORITY_MISSING";
            gate.reasonEn = "Execution gate requires at least one binding decision (HARD_LOCK or SOFT_DECISION).";
            return gate;
        }

        std::size_t bindingCount = 0;
        for (auto const& decId : decisionIds)
        {
            auto dec = repo_.GetDecision(decId);
            if (!dec)
            {
                gate.blockingDecisionIds.push_back(decId);
                gate.errorCode = "AUTHORITY_MISSING";
                gate.reasonEn = "Referenced decision does not exist.";
                continue;
            }
            if (dec->projectId != projectId || dec->approvedEpoch != expectedEpoch)
            {
                gate.blockingDecisionIds.push_back(decId);
                gate.errorCode = "EPOCH_MISMATCH";
                gate.reasonEn = "Referenced decision does not match project or current epoch.";
                continue;
            }
            if (dec->quarantined)
            {
                gate.blockingDecisionIds.push_back(decId);
                gate.errorCode = "AUTHORITY_STALE";
                gate.reasonEn = "Referenced decision is quarantined pending re-evaluation.";
                continue;
            }
            if (IsDecisionSuperseded(projectId, dec->decisionId))
            {
                gate.blockingDecisionIds.push_back(decId);
                gate.errorCode = "AUTHORITY_STALE";
                gate.reasonEn = "Referenced decision has been superseded by a newer revision.";
                continue;
            }
            // ASSUMPTION and OPEN never authorize a positive execution gate.
            if (dec->disposition == DecisionDisposition::Assumption ||
                dec->disposition == DecisionDisposition::Open)
            {
                gate.blockingDecisionIds.push_back(decId);
                gate.errorCode = "DECISION_NOT_BINDING";
                gate.reasonEn = std::string("Decision disposition ") +
                    DecisionDispositionText(dec->disposition) +
                    " cannot authorize execution or satisfy a positive gate.";
                continue;
            }
            ++bindingCount;
        }

        if (!gate.blockingDecisionIds.empty()) return gate;

        if (requireAtLeastOneBindingDecision && bindingCount == 0)
        {
            gate.errorCode = "DECISION_NOT_BINDING";
            gate.reasonEn = "No valid binding HARD_LOCK or SOFT_DECISION present.";
            return gate;
        }

        gate.authorized = true;
        gate.reasonEn = "All requirements approved and all binding decisions valid for current epoch.";
        return gate;
    }

    ServiceResult<WorkRequestRecord> RequirementDecisionService::AuthorizeWorkRequest(
        std::string const& workRequestId,
        std::uint64_t expectedEpoch,
        std::string const& commandId,
        PolicyCheckResult const& policyCheck)
    {
        std::lock_guard lock(mutex_);
        ServiceResult<WorkRequestRecord> res;

        auto existing = repo_.GetWorkRequest(workRequestId);
        if (!existing)
        {
            res.errorCode = "PRECONDITION_FAILED";
            res.messageEn = "WorkRequest not found.";
            return res;
        }
        if (existing->approvedEpoch != expectedEpoch)
        {
            res.errorCode = "EPOCH_MISMATCH";
            res.messageEn = "WorkRequest epoch does not match expected project epoch.";
            return res;
        }
        if (commandId.empty())
        {
            res.errorCode = "AUTHORITY_MISSING";
            res.messageEn = "WorkRequest authorization requires a controller command ID.";
            return res;
        }
        if (policyCheck.verdict != PolicyVerdict::Permitted)
        {
            WorkRequestRecord blocked = *existing;
            blocked.status = WorkRequestStatus::Blocked;
            blocked.blockReasonEn = policyCheck.denyReasonEn.empty()
                ? "Policy denied WorkRequest authorization."
                : policyCheck.denyReasonEn;
            blocked.updatedAtUtc = UtcTimestampNow();
            std::string err;
            repo_.SaveWorkRequest(blocked, err);
            res.errorCode = "POLICY_DENIED";
            res.messageEn = blocked.blockReasonEn;
            res.value = blocked;
            return res;
        }

        auto const gate = EvaluateExecutionGate(
            existing->projectId, expectedEpoch,
            existing->requirementIds, existing->decisionIds, true);
        if (!gate.authorized)
        {
            WorkRequestRecord blocked = *existing;
            blocked.status = WorkRequestStatus::Blocked;
            blocked.blockReasonEn = gate.reasonEn;
            blocked.updatedAtUtc = UtcTimestampNow();
            std::string err;
            repo_.SaveWorkRequest(blocked, err);
            res.errorCode = gate.errorCode;
            res.messageEn = gate.reasonEn;
            res.value = blocked;
            return res;
        }

        WorkRequestRecord auth = *existing;
        auth.status = WorkRequestStatus::Authorized;
        auth.authorizationCommandId = commandId;
        auth.policyRuleId = policyCheck.policyRuleId;
        auth.blockReasonEn.clear();
        auth.updatedAtUtc = UtcTimestampNow();
        auto const digestOpt = ComputeWorkRequestDigest(auth);
        if (digestOpt) auth.recordDigest = *digestOpt;

        std::string err;
        if (!repo_.SaveWorkRequest(auth, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }

        res.ok = true;
        res.value = auth;
        res.messageEn = "WorkRequest authorized.";
        return res;
    }

    std::optional<RequirementRecord> RequirementDecisionService::GetRequirement(std::string const& requirementId) const
    {
        return repo_.GetRequirement(requirementId);
    }

    std::vector<RequirementRecord> RequirementDecisionService::ListRequirements(std::string const& projectId) const
    {
        return repo_.ListRequirements(projectId);
    }

    std::optional<DecisionRecord> RequirementDecisionService::GetDecision(std::string const& decisionId) const
    {
        return repo_.GetDecision(decisionId);
    }

    std::vector<DecisionRecord> RequirementDecisionService::ListDecisions(std::string const& projectId) const
    {
        return repo_.ListDecisions(projectId);
    }

    std::optional<WorkRequestRecord> RequirementDecisionService::GetWorkRequest(std::string const& workRequestId) const
    {
        return repo_.GetWorkRequest(workRequestId);
    }
}
