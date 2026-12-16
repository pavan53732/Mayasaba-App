#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS 1
#endif
#include "RequirementDecisionService.h"
#include "Storage.h"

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

    bool InMemoryRequirementDecisionRepository::SaveResearchAssignment(ResearchAssignmentRecord const& record, std::string&)
    {
        std::lock_guard lock(mutex_);
        researchAssignments_[record.assignmentId] = record;
        return true;
    }

    std::optional<ResearchAssignmentRecord> InMemoryRequirementDecisionRepository::GetResearchAssignment(
        std::string const& assignmentId) const
    {
        std::lock_guard lock(mutex_);
        auto it = researchAssignments_.find(assignmentId);
        if (it == researchAssignments_.end()) return std::nullopt;
        return it->second;
    }

    std::vector<ResearchAssignmentRecord> InMemoryRequirementDecisionRepository::ListResearchAssignments(
        std::string const& projectId) const
    {
        std::lock_guard lock(mutex_);
        std::vector<ResearchAssignmentRecord> out;
        for (auto const& [id, rec] : researchAssignments_)
        {
            if (rec.projectId == projectId) out.push_back(rec);
        }
        std::sort(out.begin(), out.end(), [](auto const& a, auto const& b) {
            if (a.createdAtUtc != b.createdAtUtc) return a.createdAtUtc < b.createdAtUtc;
            return a.assignmentId < b.assignmentId;
        });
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
    // SqliteRequirementDecisionRepository (delegates all durable state to Storage)
    // ------------------------------------------------------------------

    struct SqliteRequirementDecisionRepository::Impl
    {
        mayasaba::Storage& storage;

        explicit Impl(mayasaba::Storage& s)
            : storage(s)
        {
        }
    };

    namespace
    {
        RequirementStorageRecord ToStorageReq(RequirementRecord const& r)
        {
            RequirementStorageRecord s;
            s.requirementId = r.requirementId;
            s.projectId = r.projectId;
            s.version = r.version;
            s.approvedEpoch = r.approvedEpoch;
            s.contextDigest = r.contextDigest;
            s.sourceContributionId = r.sourceContributionId;
            s.sourceWorkRequestId = r.sourceWorkRequestId;
            s.title = r.title;
            s.statement = r.statement;
            s.acceptanceCriteriaJson = SerializeStringList(r.acceptanceCriteria);
            s.linkedDecisionIdsJson = SerializeStringList(r.linkedDecisionIds);
            s.status = RequirementStatusText(r.status);
            s.predecessorRequirementId = r.predecessorRequirementId;
            s.approvalId = r.approvalId;
            s.recordDigest = r.recordDigest;
            s.createdAtUtc = r.createdAtUtc;
            s.updatedAtUtc = r.updatedAtUtc;
            return s;
        }

        RequirementRecord FromStorageReq(RequirementStorageRecord const& s)
        {
            RequirementRecord r;
            r.requirementId = s.requirementId;
            r.projectId = s.projectId;
            r.version = s.version;
            r.approvedEpoch = s.approvedEpoch;
            r.contextDigest = s.contextDigest;
            r.sourceContributionId = s.sourceContributionId;
            r.sourceWorkRequestId = s.sourceWorkRequestId;
            r.title = s.title;
            r.statement = s.statement;
            r.acceptanceCriteria = ParseStringList(s.acceptanceCriteriaJson);
            r.linkedDecisionIds = ParseStringList(s.linkedDecisionIdsJson);
            r.status = ParseRequirementStatus(s.status).value_or(RequirementStatus::Proposed);
            r.predecessorRequirementId = s.predecessorRequirementId;
            r.approvalId = s.approvalId;
            r.recordDigest = s.recordDigest;
            r.createdAtUtc = s.createdAtUtc;
            r.updatedAtUtc = s.updatedAtUtc;
            return r;
        }

        DecisionStorageRecord ToStorageDec(DecisionRecord const& d)
        {
            DecisionStorageRecord s;
            s.decisionId = d.decisionId;
            s.projectId = d.projectId;
            s.decisionPointId = d.decisionPointId;
            s.sourceRoundId = d.sourceRoundId;
            s.sourceOutcome = d.sourceOutcome;
            s.version = d.version;
            s.approvedEpoch = d.approvedEpoch;
            s.contextDigest = d.contextDigest;
            s.question = d.question;
            s.resolution = d.resolution;
            s.rationale = d.rationale;
            s.alternativesJson = SerializeStringList(d.alternativesConsidered);
            s.rejectedAlternativesJson = SerializeStringList(d.rejectedAlternatives);
            s.residualRisksJson = SerializeStringList(d.residualRisks);
            s.claimIdsJson = SerializeStringList(d.claimIds);
            s.positionIdsJson = SerializeStringList(d.positionIds);
            s.evidenceIdsJson = SerializeStringList(d.evidenceIds);
            s.synthesisId = d.synthesisId;
            s.synthesisDigest = d.synthesisDigest;
            s.evaluationMatrixDigest = d.evaluationMatrixDigest;
            s.authorityCommandId = d.authorityCommandId;
            s.userApprovalId = d.userApprovalId;
            s.disposition = DecisionDispositionText(d.disposition);
            s.affectedRequirementIdsJson = SerializeStringList(d.affectedRequirementIds);
            s.affectedContractIdsJson = SerializeStringList(d.affectedContractIds);
            s.affectedTaskIdsJson = SerializeStringList(d.affectedTaskIds);
            s.predecessorDecisionId = d.predecessorDecisionId;
            s.quarantined = d.quarantined;
            s.quarantineReasonEn = d.quarantineReasonEn;
            s.schemaVersion = d.schemaVersion;
            s.recordDigest = d.recordDigest;
            s.createdAtUtc = d.createdAtUtc;
            return s;
        }

        DecisionRecord FromStorageDec(DecisionStorageRecord const& s)
        {
            DecisionRecord d;
            d.decisionId = s.decisionId;
            d.projectId = s.projectId;
            d.decisionPointId = s.decisionPointId;
            d.sourceRoundId = s.sourceRoundId;
            d.sourceOutcome = s.sourceOutcome;
            d.version = s.version;
            d.approvedEpoch = s.approvedEpoch;
            d.contextDigest = s.contextDigest;
            d.question = s.question;
            d.resolution = s.resolution;
            d.rationale = s.rationale;
            d.alternativesConsidered = ParseStringList(s.alternativesJson);
            d.rejectedAlternatives = ParseStringList(s.rejectedAlternativesJson);
            d.residualRisks = ParseStringList(s.residualRisksJson);
            d.claimIds = ParseStringList(s.claimIdsJson);
            d.positionIds = ParseStringList(s.positionIdsJson);
            d.evidenceIds = ParseStringList(s.evidenceIdsJson);
            d.synthesisId = s.synthesisId;
            d.synthesisDigest = s.synthesisDigest;
            d.evaluationMatrixDigest = s.evaluationMatrixDigest;
            d.authorityCommandId = s.authorityCommandId;
            d.userApprovalId = s.userApprovalId;
            d.disposition = ParseDecisionDisposition(s.disposition).value_or(DecisionDisposition::Open);
            d.affectedRequirementIds = ParseStringList(s.affectedRequirementIdsJson);
            d.affectedContractIds = ParseStringList(s.affectedContractIdsJson);
            d.affectedTaskIds = ParseStringList(s.affectedTaskIdsJson);
            d.predecessorDecisionId = s.predecessorDecisionId;
            d.quarantined = s.quarantined;
            d.quarantineReasonEn = s.quarantineReasonEn;
            d.schemaVersion = s.schemaVersion;
            d.recordDigest = s.recordDigest;
            d.createdAtUtc = s.createdAtUtc;
            return d;
        }

        WorkRequestStorageRecord ToStorageWr(WorkRequestRecord const& w)
        {
            WorkRequestStorageRecord s;
            s.workRequestId = w.workRequestId;
            s.projectId = w.projectId;
            s.contributionId = w.contributionId;
            s.operationId = w.operationId;
            s.idempotencyKey = w.idempotencyKey;
            s.approvedEpoch = w.approvedEpoch;
            s.contextDigest = w.contextDigest;
            s.normalizedScope = w.normalizedScope;
            s.requirementIdsJson = SerializeStringList(w.requirementIds);
            s.decisionIdsJson = SerializeStringList(w.decisionIds);
            s.status = WorkRequestStatusText(w.status);
            s.authorizationCommandId = w.authorizationCommandId;
            s.policyRuleId = w.policyRuleId;
            s.blockReasonEn = w.blockReasonEn;
            s.recordDigest = w.recordDigest;
            s.createdAtUtc = w.createdAtUtc;
            s.updatedAtUtc = w.updatedAtUtc;
            return s;
        }

        WorkRequestRecord FromStorageWr(WorkRequestStorageRecord const& s)
        {
            WorkRequestRecord w;
            w.workRequestId = s.workRequestId;
            w.projectId = s.projectId;
            w.contributionId = s.contributionId;
            w.operationId = s.operationId;
            w.idempotencyKey = s.idempotencyKey;
            w.approvedEpoch = s.approvedEpoch;
            w.contextDigest = s.contextDigest;
            w.normalizedScope = s.normalizedScope;
            w.requirementIds = ParseStringList(s.requirementIdsJson);
            w.decisionIds = ParseStringList(s.decisionIdsJson);
            w.status = ParseWorkRequestStatus(s.status).value_or(WorkRequestStatus::Requested);
            w.authorizationCommandId = s.authorizationCommandId;
            w.policyRuleId = s.policyRuleId;
            w.blockReasonEn = s.blockReasonEn;
            w.recordDigest = s.recordDigest;
            w.createdAtUtc = s.createdAtUtc;
            w.updatedAtUtc = s.updatedAtUtc;
            return w;
        }

        ResearchAssignmentStorageRecord ToStorageRa(ResearchAssignmentRecord const& a)
        {
            ResearchAssignmentStorageRecord s;
            s.assignmentId = a.assignmentId;
            s.projectId = a.projectId;
            s.questionId = a.questionId;
            s.questionEn = a.questionEn;
            s.approvedEpoch = a.approvedEpoch;
            s.contextDigest = a.contextDigest;
            s.authorizedScopeDigest = a.authorizedScopeDigest;
            s.researchScope = a.researchScope;
            s.evidenceRequirements = a.evidenceRequirements;
            s.budgetRequirements = a.budgetRequirements;
            s.state = a.state;
            s.authorizationCommandId = a.authorizationCommandId;
            s.policyRuleId = a.policyRuleId;
            s.createdAtUtc = a.createdAtUtc;
            s.updatedAtUtc = a.updatedAtUtc;
            return s;
        }

        ResearchAssignmentRecord FromStorageRa(ResearchAssignmentStorageRecord const& s)
        {
            ResearchAssignmentRecord a;
            a.assignmentId = s.assignmentId;
            a.projectId = s.projectId;
            a.questionId = s.questionId;
            a.questionEn = s.questionEn;
            a.approvedEpoch = s.approvedEpoch;
            a.contextDigest = s.contextDigest;
            a.authorizedScopeDigest = s.authorizedScopeDigest;
            a.researchScope = s.researchScope;
            a.evidenceRequirements = s.evidenceRequirements;
            a.budgetRequirements = s.budgetRequirements;
            a.state = s.state;
            a.authorizationCommandId = s.authorizationCommandId;
            a.policyRuleId = s.policyRuleId;
            a.createdAtUtc = s.createdAtUtc;
            a.updatedAtUtc = s.updatedAtUtc;
            return a;
        }
    }

    SqliteRequirementDecisionRepository::SqliteRequirementDecisionRepository(mayasaba::Storage& storage)
        : impl_(std::make_unique<Impl>(storage))
    {
    }

    SqliteRequirementDecisionRepository::~SqliteRequirementDecisionRepository() = default;

    bool SqliteRequirementDecisionRepository::SaveRequirement(RequirementRecord const& r, std::string& errorEn)
    {
        try
        {
            impl_->storage.SaveRequirement(ToStorageReq(r));
            return true;
        }
        catch (std::exception const& ex)
        {
            errorEn = ex.what();
            return false;
        }
    }

    std::optional<RequirementRecord> SqliteRequirementDecisionRepository::GetRequirement(std::string const& requirementId) const
    {
        auto rec = impl_->storage.GetRequirement(requirementId);
        if (!rec.has_value()) return std::nullopt;
        return FromStorageReq(*rec);
    }

    std::vector<RequirementRecord> SqliteRequirementDecisionRepository::ListRequirements(std::string const& projectId) const
    {
        std::vector<RequirementRecord> out;
        for (auto const& rec : impl_->storage.ListRequirements(projectId))
            out.push_back(FromStorageReq(rec));
        return out;
    }

    bool SqliteRequirementDecisionRepository::SaveDecision(DecisionRecord const& d, std::string& errorEn)
    {
        try
        {
            impl_->storage.SaveDecision(ToStorageDec(d));
            return true;
        }
        catch (std::exception const& ex)
        {
            errorEn = ex.what();
            return false;
        }
    }

    std::optional<DecisionRecord> SqliteRequirementDecisionRepository::GetDecision(std::string const& decisionId) const
    {
        auto rec = impl_->storage.GetDecision(decisionId);
        if (!rec.has_value()) return std::nullopt;
        return FromStorageDec(*rec);
    }

    std::vector<DecisionRecord> SqliteRequirementDecisionRepository::ListDecisions(std::string const& projectId) const
    {
        std::vector<DecisionRecord> out;
        for (auto const& rec : impl_->storage.ListDecisions(projectId))
            out.push_back(FromStorageDec(rec));
        return out;
    }

    bool SqliteRequirementDecisionRepository::SetDecisionQuarantine(
        std::string const& decisionId, bool quarantined, std::string const& reasonEn, std::string& errorEn)
    {
        try
        {
            if (!impl_->storage.SetDecisionQuarantine(decisionId, quarantined, reasonEn))
            {
                errorEn = "Decision record not found.";
                return false;
            }
            return true;
        }
        catch (std::exception const& ex)
        {
            errorEn = ex.what();
            return false;
        }
    }

    bool SqliteRequirementDecisionRepository::SaveValidityAssessment(
        DecisionValidityAssessment const& a, std::string& errorEn)
    {
        try
        {
            DecisionValidityStorageRecord s;
            s.assessmentId = a.assessmentId;
            s.projectId = a.projectId;
            s.decisionId = a.decisionId;
            s.evaluatedEpoch = a.evaluatedEpoch;
            s.valid = a.valid;
            s.staleEvidence = a.staleEvidence;
            s.requirementConflict = a.requirementConflict;
            s.quarantined = a.quarantined;
            s.invalidatedEvidenceIdsJson = SerializeStringList(a.invalidatedEvidenceIds);
            s.affectedTaskIdsJson = SerializeStringList(a.affectedTaskIds);
            s.summaryEn = a.summaryEn;
            s.assessedAtUtc = a.assessedAtUtc;
            impl_->storage.SaveDecisionValidityAssessment(s);
            return true;
        }
        catch (std::exception const& ex)
        {
            errorEn = ex.what();
            return false;
        }
    }

    std::vector<DecisionValidityAssessment> SqliteRequirementDecisionRepository::ListValidityAssessments(
        std::string const& decisionId) const
    {
        std::vector<DecisionValidityAssessment> out;
        for (auto const& s : impl_->storage.ListDecisionValidityAssessments(decisionId))
        {
            DecisionValidityAssessment a;
            a.assessmentId = s.assessmentId;
            a.projectId = s.projectId;
            a.decisionId = s.decisionId;
            a.evaluatedEpoch = s.evaluatedEpoch;
            a.valid = s.valid;
            a.staleEvidence = s.staleEvidence;
            a.requirementConflict = s.requirementConflict;
            a.quarantined = s.quarantined;
            a.invalidatedEvidenceIds = ParseStringList(s.invalidatedEvidenceIdsJson);
            a.affectedTaskIds = ParseStringList(s.affectedTaskIdsJson);
            a.summaryEn = s.summaryEn;
            a.assessedAtUtc = s.assessedAtUtc;
            out.push_back(std::move(a));
        }
        return out;
    }

    bool SqliteRequirementDecisionRepository::SaveWorkRequest(WorkRequestRecord const& w, std::string& errorEn)
    {
        try
        {
            impl_->storage.SaveWorkRequest(ToStorageWr(w));
            return true;
        }
        catch (std::exception const& ex)
        {
            errorEn = ex.what();
            return false;
        }
    }

    std::optional<WorkRequestRecord> SqliteRequirementDecisionRepository::GetWorkRequest(std::string const& workRequestId) const
    {
        auto rec = impl_->storage.GetWorkRequest(workRequestId);
        if (!rec.has_value()) return std::nullopt;
        return FromStorageWr(*rec);
    }

    std::vector<WorkRequestRecord> SqliteRequirementDecisionRepository::ListWorkRequests(std::string const& projectId) const
    {
        std::vector<WorkRequestRecord> out;
        for (auto const& rec : impl_->storage.ListWorkRequests(projectId))
            out.push_back(FromStorageWr(rec));
        return out;
    }

    bool SqliteRequirementDecisionRepository::SaveResearchAssignment(
        ResearchAssignmentRecord const& a, std::string& errorEn)
    {
        try
        {
            impl_->storage.SaveResearchAssignment(ToStorageRa(a));
            return true;
        }
        catch (std::exception const& ex)
        {
            errorEn = ex.what();
            return false;
        }
    }

    std::optional<ResearchAssignmentRecord> SqliteRequirementDecisionRepository::GetResearchAssignment(
        std::string const& assignmentId) const
    {
        auto rec = impl_->storage.GetResearchAssignment(assignmentId);
        if (!rec.has_value()) return std::nullopt;
        return FromStorageRa(*rec);
    }

    std::vector<ResearchAssignmentRecord> SqliteRequirementDecisionRepository::ListResearchAssignments(
        std::string const& projectId) const
    {
        std::vector<ResearchAssignmentRecord> out;
        for (auto const& rec : impl_->storage.ListResearchAssignments(projectId))
            out.push_back(FromStorageRa(rec));
        return out;
    }

    std::optional<std::pair<std::string, std::string>> SqliteRequirementDecisionRepository::FindIdempotency(
        std::string const& key) const
    {
        return impl_->storage.FindRequirementDecisionIdempotency(key);
    }

    bool SqliteRequirementDecisionRepository::SaveIdempotency(
        std::string const& key, std::string const& payloadDigest, std::string const& resultRecordId, std::string& errorEn)
    {
        try
        {
            impl_->storage.SaveRequirementDecisionIdempotency(key, payloadDigest, resultRecordId);
            return true;
        }
        catch (std::exception const& ex)
        {
            errorEn = ex.what();
            return false;
        }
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

    ServiceResult<ResearchAssignmentRecord> RequirementDecisionService::AuthorizeResearchAssignment(
        std::string const& projectId,
        std::uint64_t approvedEpoch,
        std::string const& contextDigest,
        std::string const& questionEn,
        std::string const& researchScope,
        std::string const& evidenceRequirements,
        std::string const& budgetRequirements,
        std::string const& authorizationCommandId,
        std::string const& idempotencyKey)
    {
        std::lock_guard lock(mutex_);
        ServiceResult<ResearchAssignmentRecord> res;

        if (projectId.empty() || questionEn.empty() || contextDigest.empty() ||
            researchScope.empty() || authorizationCommandId.empty())
        {
            res.errorCode = "SCHEMA_INVALID";
            res.messageEn = "A research assignment requires a project, question, context digest, research scope, and authorization command.";
            return res;
        }
        if (approvedEpoch == 0)
        {
            res.errorCode = "EPOCH_INVALID";
            res.messageEn = "A research assignment requires a positive approved project epoch.";
            return res;
        }
        // The shared fail-closed English prose gate (mayasaba::IsEnglishAgentProse,
        // the same gate the council and research paths use). No local word list:
        // unrecognized text is refused rather than previewed.
        if (!mayasaba::IsEnglishAgentProse(questionEn))
        {
            res.errorCode = "LANGUAGE_ADMISSION_BLOCKED";
            res.messageEn = "The research question failed the fail-closed English prose gate; nothing was recorded.";
            return res;
        }
        if (!mayasaba::IsEnglishAgentProse(researchScope))
        {
            res.errorCode = "LANGUAGE_ADMISSION_BLOCKED";
            res.messageEn = "The research scope failed the fail-closed English prose gate; nothing was recorded.";
            return res;
        }
        // The requirement prose is Mayasaba-owned English text too, and it is
        // persisted, so it passes the same gate rather than only the constants
        // happening to be English today.
        if (!evidenceRequirements.empty() && !mayasaba::IsEnglishAgentProse(evidenceRequirements))
        {
            res.errorCode = "LANGUAGE_ADMISSION_BLOCKED";
            res.messageEn = "The research evidence requirements failed the fail-closed English prose gate; nothing was recorded.";
            return res;
        }
        if (!budgetRequirements.empty() && !mayasaba::IsEnglishAgentProse(budgetRequirements))
        {
            res.errorCode = "LANGUAGE_ADMISSION_BLOCKED";
            res.messageEn = "The research budget requirements failed the fail-closed English prose gate; nothing was recorded.";
            return res;
        }

        // authorizedScopeDigest is the lowercase SHA-256 hex of the JCS form of
        // exactly what this assignment authorizes: project, question and epoch.
        // The epoch is encoded as a JSON string, matching this service's other
        // digest inputs, so a uint64 counter never becomes a non-I-JSON number.
        std::string const scopeJson =
            "{\"project_id\":" + JsonQuote(projectId) +
            ",\"question\":" + JsonQuote(questionEn) +
            ",\"approved_epoch\":" + JsonQuote(std::to_string(approvedEpoch)) + "}";
        auto const scopeDigest = ComputeJcsSha256(scopeJson);
        if (!scopeDigest)
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = "Failed to canonicalize the research assignment scope.";
            return res;
        }

        // Idempotency payload: every field that makes this assignment a distinct
        // authorization. A retry for the same question therefore matches, while a
        // reused key naming another project, epoch, context or scope conflicts.
        std::string const payloadJson =
            "{\"project_id\":" + JsonQuote(projectId) +
            ",\"question\":" + JsonQuote(questionEn) +
            ",\"approved_epoch\":" + JsonQuote(std::to_string(approvedEpoch)) +
            ",\"context_digest\":" + JsonQuote(contextDigest) +
            ",\"research_scope\":" + JsonQuote(researchScope) + "}";
        auto const payloadDigest = ComputeJcsSha256(payloadJson);
        if (!payloadDigest)
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = "Failed to canonicalize the research assignment idempotency payload.";
            return res;
        }

        if (!idempotencyKey.empty())
        {
            if (auto prior = repo_.FindIdempotency("research_assign:" + idempotencyKey))
            {
                if (prior->first != *payloadDigest)
                {
                    res.errorCode = "IDEMPOTENCY_CONFLICT";
                    res.messageEn = "Idempotency key reused with a different research assignment payload.";
                    return res;
                }
                auto existing = repo_.GetResearchAssignment(prior->second);
                if (!existing)
                {
                    res.errorCode = "PRECONDITION_FAILED";
                    res.messageEn = "The recorded research assignment for this idempotency key is missing.";
                    return res;
                }
                // A duplicate retry may only reuse an assignment that is still
                // active. Returning a CONSUMED, REVOKED or STALE record as
                // authority would let an already-spent authorization run again.
                if (existing->state != "AUTHORIZED")
                {
                    res.errorCode = "ASSIGNMENT_NOT_ACTIVE";
                    res.messageEn = "The recorded research assignment for this idempotency key is not active (state: " +
                        existing->state + "); it cannot authorize another run.";
                    return res;
                }
                res.ok = true;
                res.duplicate = true;
                res.value = std::move(existing);
                res.messageEn = "Duplicate research assignment reconciled to the existing record.";
                return res;
            }
        }

        ResearchAssignmentRecord rec;
        rec.assignmentId = NewUuid();
        rec.projectId = projectId;
        rec.questionId = NewUuid();
        rec.questionEn = questionEn;
        rec.approvedEpoch = approvedEpoch;
        rec.contextDigest = contextDigest;
        rec.authorizedScopeDigest = *scopeDigest;
        rec.researchScope = researchScope;
        rec.evidenceRequirements = evidenceRequirements;
        rec.budgetRequirements = budgetRequirements;
        rec.state = "AUTHORIZED";
        rec.authorizationCommandId = authorizationCommandId;
        rec.policyRuleId = "RESEARCH_NATIVE_WEB_READ_ONLY";
        rec.createdAtUtc = UtcTimestampNow();
        rec.updatedAtUtc = rec.createdAtUtc;

        std::string err;
        if (!repo_.SaveResearchAssignment(rec, err))
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = err;
            return res;
        }
        if (!idempotencyKey.empty())
        {
            // Never report success when the idempotency identity was not
            // recorded: a later retry would create a second authority record.
            std::string idemErr;
            if (!repo_.SaveIdempotency("research_assign:" + idempotencyKey,
                                       *payloadDigest, rec.assignmentId, idemErr))
            {
                res.errorCode = "INTERNAL_ERROR";
                res.messageEn = "The research assignment " + rec.assignmentId +
                    " was recorded, but its idempotency identity could not be saved (" +
                    (idemErr.empty() ? std::string("no reason reported") : idemErr) +
                    "). Do not retry blindly; reconcile the recorded assignment first.";
                return res;
            }
        }

        res.ok = true;
        res.value = std::move(rec);
        res.messageEn = "Research assignment authorized and recorded.";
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
