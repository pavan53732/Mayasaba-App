#include "EvidenceExport.h"

#include "CanonicalJson.h"
#include "Sha256Hex.h"

#include <algorithm>
#include <array>
#include <exception>
#include <fstream>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace mayasaba::evidence::exporting
{
    namespace
    {
        // ------------------------------------------------------------------
        // Registered English vocabulary. Nothing user-supplied is ever
        // concatenated into these strings except record identities in the
        // manifest, which are opaque ids.
        // ------------------------------------------------------------------

        struct SectionNameEntry
        {
            ExportSection section;
            char const* name;
        };

        constexpr std::array<SectionNameEntry, 13> kSectionNames{ {
            { ExportSection::Project, "PROJECT" },
            { ExportSection::Requirements, "REQUIREMENTS" },
            { ExportSection::Decisions, "DECISIONS" },
            { ExportSection::Contributions, "CONTRIBUTIONS" },
            { ExportSection::CouncilDecisionPoints, "COUNCIL_DECISION_POINTS" },
            { ExportSection::Tasks, "TASKS" },
            { ExportSection::Leases, "LEASES" },
            { ExportSection::ValidationVerdicts, "VALIDATION_VERDICTS" },
            { ExportSection::PublicationJournal, "PUBLICATION_JOURNAL" },
            { ExportSection::DeliverySummaries, "DELIVERY_SUMMARIES" },
            { ExportSection::EvidenceManifests, "EVIDENCE_MANIFESTS" },
            { ExportSection::WorkRequests, "WORK_REQUESTS" },
            { ExportSection::EngineeringRequests, "ENGINEERING_REQUESTS" },
        } };

        struct CompletenessEntry
        {
            SectionCompleteness completeness;
            char const* name;
        };

        constexpr std::array<CompletenessEntry, 3> kCompletenessNames{ {
            { SectionCompleteness::Complete, "COMPLETE" },
            { SectionCompleteness::Partial, "PARTIAL" },
            { SectionCompleteness::Missing, "MISSING" },
        } };

        struct RedactionEntry
        {
            RedactionReason reason;
            char const* code;
            char const* text;
        };

        constexpr std::array<RedactionEntry, 6> kRedactions{ {
            { RedactionReason::LocalFilesystemPath, "LOCAL_FILESYSTEM_PATH",
                "local filesystem path is not exported" },
            { RedactionReason::UnsavedDraftText, "UNSAVED_DRAFT_TEXT",
                "unsaved draft text is not exported" },
            { RedactionReason::HostFileIdentity, "HOST_FILE_IDENTITY",
                "host file identity is not exported" },
            { RedactionReason::UnclassifiedPayload, "UNCLASSIFIED_PAYLOAD",
                "unclassified payload content (which may hold raw CLI output or private agent reasoning) is not exported" },
            { RedactionReason::FreeFormText, "FREE_FORM_TEXT",
                "free-form text is not exported; the record identity is recorded instead" },
            { RedactionReason::DiagnosticText, "DIAGNOSTIC_TEXT",
                "free-form diagnostic text is not exported; the recorded status remains" },
        } };

        // ------------------------------------------------------------------
        // Deterministic JSON value tree. Canonicalization is done once by
        // CanonicalJson, so this only has to produce valid JSON, not the
        // canonical form.
        // ------------------------------------------------------------------

        struct JsonValue
        {
            enum class Kind
            {
                String,
                Integer,
                Unsigned,
                Boolean,
                Object,
                Array,
            };

            Kind kind{ Kind::String };
            std::string text;
            std::int64_t integer{ 0 };
            std::uint64_t unsignedValue{ 0 };
            bool boolean{ false };
            std::vector<std::pair<std::string, JsonValue>> members;
            std::vector<JsonValue> elements;

            static JsonValue String(std::string value)
            {
                JsonValue result;
                result.kind = Kind::String;
                result.text = std::move(value);
                return result;
            }

            static JsonValue Integer(std::int64_t value)
            {
                JsonValue result;
                result.kind = Kind::Integer;
                result.integer = value;
                return result;
            }

            static JsonValue Unsigned(std::uint64_t value)
            {
                JsonValue result;
                result.kind = Kind::Unsigned;
                result.unsignedValue = value;
                return result;
            }

            static JsonValue Boolean(bool value)
            {
                JsonValue result;
                result.kind = Kind::Boolean;
                result.boolean = value;
                return result;
            }

            static JsonValue Object()
            {
                JsonValue result;
                result.kind = Kind::Object;
                return result;
            }

            static JsonValue Array()
            {
                JsonValue result;
                result.kind = Kind::Array;
                return result;
            }

            JsonValue& Add(std::string key, JsonValue value)
            {
                members.emplace_back(std::move(key), std::move(value));
                return members.back().second;
            }

            JsonValue& Push(JsonValue value)
            {
                elements.push_back(std::move(value));
                return elements.back();
            }
        };

        void AppendEscapedString(std::string_view input, std::string& output)
        {
            static constexpr char kHex[] = "0123456789abcdef";
            output.push_back('"');
            for (unsigned char const unit : input)
            {
                switch (unit)
                {
                case '"': output += "\\\""; break;
                case '\\': output += "\\\\"; break;
                case '\b': output += "\\b"; break;
                case '\f': output += "\\f"; break;
                case '\n': output += "\\n"; break;
                case '\r': output += "\\r"; break;
                case '\t': output += "\\t"; break;
                default:
                    if (unit < 0x20)
                    {
                        output += "\\u00";
                        output.push_back(kHex[(unit >> 4) & 0x0F]);
                        output.push_back(kHex[unit & 0x0F]);
                    }
                    else
                    {
                        output.push_back(static_cast<char>(unit));
                    }
                    break;
                }
            }
            output.push_back('"');
        }

        void SerializeValue(JsonValue const& value, std::string& output)
        {
            switch (value.kind)
            {
            case JsonValue::Kind::String:
                AppendEscapedString(value.text, output);
                break;
            case JsonValue::Kind::Integer:
                output += std::to_string(value.integer);
                break;
            case JsonValue::Kind::Unsigned:
                output += std::to_string(value.unsignedValue);
                break;
            case JsonValue::Kind::Boolean:
                output += value.boolean ? "true" : "false";
                break;
            case JsonValue::Kind::Object:
                output.push_back('{');
                for (std::size_t index = 0; index < value.members.size(); ++index)
                {
                    if (index != 0)
                    {
                        output.push_back(',');
                    }
                    AppendEscapedString(value.members[index].first, output);
                    output.push_back(':');
                    SerializeValue(value.members[index].second, output);
                }
                output.push_back('}');
                break;
            case JsonValue::Kind::Array:
                output.push_back('[');
                for (std::size_t index = 0; index < value.elements.size(); ++index)
                {
                    if (index != 0)
                    {
                        output.push_back(',');
                    }
                    SerializeValue(value.elements[index], output);
                }
                output.push_back(']');
                break;
            }
        }

        void PutString(JsonValue& object, char const* key, std::string const& value)
        {
            object.Add(key, JsonValue::String(value));
        }

        void PutString(JsonValue& object, char const* key, std::string_view value)
        {
            object.Add(key, JsonValue::String(std::string(value)));
        }

        // Exact match for literals and `char const*` constants, so neither
        // conversion to std::string nor to std::string_view is needed.
        void PutString(JsonValue& object, char const* key, char const* value)
        {
            object.Add(key, JsonValue::String(std::string(value)));
        }

        void PutInt(JsonValue& object, char const* key, std::int64_t value)
        {
            object.Add(key, JsonValue::Integer(value));
        }

        void PutUInt(JsonValue& object, char const* key, std::uint64_t value)
        {
            object.Add(key, JsonValue::Unsigned(value));
        }

        void PutBool(JsonValue& object, char const* key, bool value)
        {
            object.Add(key, JsonValue::Boolean(value));
        }

        // The only way a field becomes redacted: the call site names the field
        // and its policy class. There is no scan of a value's content anywhere.
        void PutRedacted(JsonValue& object, char const* key, RedactionReason reason, std::size_t& redactions)
        {
            ++redactions;
            object.Add(key, JsonValue::String(RedactionMarker(reason)));
        }

        void PutStringArray(JsonValue& object, char const* key, std::vector<std::string> const& values)
        {
            JsonValue array = JsonValue::Array();
            for (auto const& value : values)
            {
                array.Push(JsonValue::String(value));
            }
            object.Add(key, std::move(array));
        }

        // ------------------------------------------------------------------
        // Field-classified record documents. Every field of every record is
        // written by name here; no record is serialized wholesale.
        // ------------------------------------------------------------------

        JsonValue AttachmentDocument(AttachmentRecord const& record, std::size_t& redactions)
        {
            JsonValue object = JsonValue::Object();
            PutString(object, "id", record.id);
            PutString(object, "projectId", record.projectId);
            PutString(object, "submissionId", record.submissionId);
            PutString(object, "fileName", record.fileName);
            PutUInt(object, "fileSize", record.fileSize);
            PutString(object, "sha256", record.sha256);
            PutString(object, "detectedType", record.detectedType);
            PutRedacted(object, "storagePath", RedactionReason::LocalFilesystemPath, redactions);
            PutRedacted(object, "sourcePath", RedactionReason::LocalFilesystemPath, redactions);
            PutString(object, "status", record.status);
            PutRedacted(object, "errorMessage", RedactionReason::DiagnosticText, redactions);
            PutUInt(object, "version", record.version);
            PutString(object, "createdAt", record.createdAt);
            return object;
        }

        JsonValue ProjectDocument(ProjectRecord const& record, std::size_t& redactions)
        {
            JsonValue object = JsonValue::Object();
            PutString(object, "id", record.id);
            PutString(object, "displayName", record.displayName);
            PutRedacted(object, "canonicalPath", RedactionReason::LocalFilesystemPath, redactions);
            PutRedacted(object, "draft", RedactionReason::UnsavedDraftText, redactions);
            PutBool(object, "closed", record.closed);
            PutInt(object, "version", record.version);
            PutString(object, "lastOpenedAt", record.lastOpenedAt);
            PutRedacted(object, "filesystemIdentity", RedactionReason::HostFileIdentity, redactions);
            PutString(object, "domainId", record.domainId);
            PutUInt(object, "approvedEpoch", record.approvedEpoch);
            PutString(object, "closureStatus", record.closureStatus);
            PutUInt(object, "admissionFenceGeneration", record.admissionFenceGeneration);
            return object;
        }

        JsonValue RequirementDocument(RequirementStorageRecord const& record, std::size_t&)
        {
            JsonValue object = JsonValue::Object();
            PutString(object, "requirementId", record.requirementId);
            PutString(object, "projectId", record.projectId);
            PutUInt(object, "version", record.version);
            PutUInt(object, "approvedEpoch", record.approvedEpoch);
            PutString(object, "contextDigest", record.contextDigest);
            PutString(object, "sourceContributionId", record.sourceContributionId);
            PutString(object, "sourceWorkRequestId", record.sourceWorkRequestId);
            PutString(object, "title", record.title);
            PutString(object, "statement", record.statement);
            PutString(object, "acceptanceCriteriaJson", record.acceptanceCriteriaJson);
            PutString(object, "linkedDecisionIdsJson", record.linkedDecisionIdsJson);
            PutString(object, "status", record.status);
            PutString(object, "predecessorRequirementId", record.predecessorRequirementId);
            PutString(object, "approvalId", record.approvalId);
            PutString(object, "recordDigest", record.recordDigest);
            PutString(object, "createdAtUtc", record.createdAtUtc);
            PutString(object, "updatedAtUtc", record.updatedAtUtc);
            return object;
        }

        JsonValue DecisionDocument(DecisionStorageRecord const& record, std::size_t&)
        {
            JsonValue object = JsonValue::Object();
            PutString(object, "decisionId", record.decisionId);
            PutString(object, "projectId", record.projectId);
            PutString(object, "decisionPointId", record.decisionPointId);
            PutString(object, "sourceRoundId", record.sourceRoundId);
            PutString(object, "sourceOutcome", record.sourceOutcome);
            PutUInt(object, "version", record.version);
            PutUInt(object, "approvedEpoch", record.approvedEpoch);
            PutString(object, "contextDigest", record.contextDigest);
            PutString(object, "question", record.question);
            PutString(object, "resolution", record.resolution);
            PutString(object, "rationale", record.rationale);
            PutString(object, "alternativesJson", record.alternativesJson);
            PutString(object, "rejectedAlternativesJson", record.rejectedAlternativesJson);
            PutString(object, "residualRisksJson", record.residualRisksJson);
            PutString(object, "claimIdsJson", record.claimIdsJson);
            PutString(object, "positionIdsJson", record.positionIdsJson);
            PutString(object, "evidenceIdsJson", record.evidenceIdsJson);
            PutString(object, "synthesisId", record.synthesisId);
            PutString(object, "synthesisDigest", record.synthesisDigest);
            PutString(object, "evaluationMatrixDigest", record.evaluationMatrixDigest);
            PutString(object, "authorityCommandId", record.authorityCommandId);
            PutString(object, "userApprovalId", record.userApprovalId);
            PutString(object, "disposition", record.disposition);
            PutString(object, "affectedRequirementIdsJson", record.affectedRequirementIdsJson);
            PutString(object, "affectedContractIdsJson", record.affectedContractIdsJson);
            PutString(object, "affectedTaskIdsJson", record.affectedTaskIdsJson);
            PutString(object, "predecessorDecisionId", record.predecessorDecisionId);
            PutBool(object, "quarantined", record.quarantined);
            PutString(object, "quarantineReasonEn", record.quarantineReasonEn);
            PutString(object, "schemaVersion", record.schemaVersion);
            PutString(object, "recordDigest", record.recordDigest);
            PutString(object, "createdAtUtc", record.createdAtUtc);
            return object;
        }

        JsonValue CouncilDecisionPointDocument(CouncilDecisionPointStorageRecord const& record, std::size_t&)
        {
            JsonValue object = JsonValue::Object();
            PutString(object, "decisionPointId", record.decisionPointId);
            PutString(object, "projectId", record.projectId);
            PutUInt(object, "projectPointOrdinal", record.projectPointOrdinal);
            PutString(object, "triggerKey", record.triggerKey);
            PutInt(object, "triggerClass", record.triggerClass);
            PutString(object, "normalizedSubject", record.normalizedSubject);
            PutString(object, "questionEn", record.questionEn);
            PutUInt(object, "approvedEpoch", record.approvedEpoch);
            PutString(object, "contextDigest", record.contextDigest);
            PutString(object, "affectedAuthorityIdsJson", record.affectedAuthorityIdsJson);
            PutString(object, "baselineContractDigest", record.baselineContractDigest);
            PutString(object, "predecessorDecisionId", record.predecessorDecisionId);
            PutBool(object, "terminal", record.terminal);
            PutInt(object, "terminalOutcome", record.terminalOutcome);
            PutUInt(object, "currentRoundNumber", record.currentRoundNumber);
            PutString(object, "roundIdsJson", record.roundIdsJson);
            PutString(object, "createdAtUtc", record.createdAtUtc);
            return object;
        }

        JsonValue TaskDocument(TaskRecord const& record, std::size_t& redactions)
        {
            JsonValue object = JsonValue::Object();
            PutString(object, "taskId", record.taskId);
            PutString(object, "projectId", record.projectId);
            PutUInt(object, "approvedEpoch", record.approvedEpoch);
            PutUInt(object, "graphRevision", record.graphRevision);
            PutString(object, "taskContractDigest", record.taskContractDigest);
            PutString(object, "state", record.state);
            PutString(object, "assignedCli", record.assignedCli);
            PutUInt(object, "recordVersion", record.recordVersion);
            PutString(object, "createdAtUtc", record.createdAtUtc);
            PutString(object, "updatedAtUtc", record.updatedAtUtc);
            PutString(object, "workRequestId", record.workRequestId);
            PutString(object, "snapshotDigest", record.snapshotDigest);
            PutString(object, "dependenciesJson", record.dependenciesJson);
            PutRedacted(object, "readScopeJson", RedactionReason::LocalFilesystemPath, redactions);
            PutRedacted(object, "writeScopeJson", RedactionReason::LocalFilesystemPath, redactions);
            PutRedacted(object, "forbiddenPathsJson", RedactionReason::LocalFilesystemPath, redactions);
            PutString(object, "allowedCapabilitiesJson", record.allowedCapabilitiesJson);
            PutString(object, "blockingCriteriaJson", record.blockingCriteriaJson);
            PutBool(object, "writeCapable", record.writeCapable);
            PutUInt(object, "maxActiveDurationMs", record.maxActiveDurationMs);
            PutUInt(object, "attemptSequence", record.attemptSequence);
            PutString(object, "activeAttemptId", record.activeAttemptId);
            PutString(object, "activeLeaseId", record.activeLeaseId);
            PutUInt(object, "minimumValidFencingVersion", record.minimumValidFencingVersion);
            PutString(object, "lastErrorEn", record.lastErrorEn);
            return object;
        }

        JsonValue LeaseDocument(LeaseRecord const& record, std::size_t&)
        {
            JsonValue object = JsonValue::Object();
            PutString(object, "leaseId", record.leaseId);
            PutString(object, "projectId", record.projectId);
            PutString(object, "taskId", record.taskId);
            PutString(object, "attemptId", record.attemptId);
            PutString(object, "cliKey", record.cliKey);
            PutString(object, "sessionId", record.sessionId);
            PutUInt(object, "approvedEpoch", record.approvedEpoch);
            PutUInt(object, "fencingVersion", record.fencingVersion);
            PutString(object, "state", record.state);
            PutUInt(object, "consumedActiveMs", record.consumedActiveMs);
            PutString(object, "createdAtUtc", record.createdAtUtc);
            PutString(object, "updatedAtUtc", record.updatedAtUtc);
            PutUInt(object, "recordVersion", record.recordVersion);
            PutUInt(object, "renewCount", record.renewCount);
            PutBool(object, "fenced", record.fenced);
            PutUInt(object, "issuedAtActiveMs", record.issuedAtActiveMs);
            PutUInt(object, "expiresAtActiveMs", record.expiresAtActiveMs);
            PutUInt(object, "maxExpiresAtActiveMs", record.maxExpiresAtActiveMs);
            PutString(object, "lastErrorEn", record.lastErrorEn);
            return object;
        }

        JsonValue ValidationVerdictDocument(ValidationVerdictStorageRecord const& record, std::size_t& redactions)
        {
            JsonValue object = JsonValue::Object();
            PutString(object, "matrixId", record.matrixId);
            PutString(object, "projectId", record.projectId);
            PutString(object, "taskId", record.taskId);
            PutString(object, "attemptId", record.attemptId);
            PutString(object, "workKind", record.workKind);
            PutString(object, "state", record.state);
            PutBool(object, "allBlockingPassed", record.allBlockingPassed);
            PutString(object, "manifestDigest", record.manifestDigest);
            PutRedacted(object, "payloadJson", RedactionReason::UnclassifiedPayload, redactions);
            PutString(object, "createdAtUtc", record.createdAtUtc);
            return object;
        }

        JsonValue PublicationJournalDocument(PublicationJournalStorageRecord const& record, std::size_t& redactions)
        {
            JsonValue object = JsonValue::Object();
            PutString(object, "publicationId", record.publicationId);
            PutString(object, "projectId", record.projectId);
            PutString(object, "taskId", record.taskId);
            PutString(object, "attemptId", record.attemptId);
            PutUInt(object, "fencingVersion", record.fencingVersion);
            PutString(object, "state", record.state);
            PutRedacted(object, "journalDirectory", RedactionReason::LocalFilesystemPath, redactions);
            PutRedacted(object, "payloadJson", RedactionReason::UnclassifiedPayload, redactions);
            PutString(object, "createdAtUtc", record.createdAtUtc);
            PutString(object, "updatedAtUtc", record.updatedAtUtc);
            return object;
        }

        JsonValue DeliverySummaryDocument(DeliverySummaryStorageRecord const& record, std::size_t& redactions)
        {
            JsonValue object = JsonValue::Object();
            PutString(object, "summaryId", record.summaryId);
            PutString(object, "publicationId", record.publicationId);
            PutString(object, "projectId", record.projectId);
            PutString(object, "taskId", record.taskId);
            PutString(object, "attemptId", record.attemptId);
            PutString(object, "disposition", record.disposition);
            PutString(object, "cardTitleEn", record.cardTitleEn);
            PutString(object, "summaryEn", record.summaryEn);
            PutRedacted(object, "payloadJson", RedactionReason::UnclassifiedPayload, redactions);
            PutString(object, "createdAtUtc", record.createdAtUtc);
            return object;
        }

        JsonValue EvidenceManifestDocument(EvidenceManifestStorageRecord const& record, std::size_t& redactions)
        {
            JsonValue object = JsonValue::Object();
            PutString(object, "manifestId", record.manifestId);
            PutString(object, "projectId", record.projectId);
            PutString(object, "taskId", record.taskId);
            PutString(object, "attemptId", record.attemptId);
            PutUInt(object, "fencingVersion", record.fencingVersion);
            PutString(object, "manifestDigest", record.manifestDigest);
            PutRedacted(object, "payloadJson", RedactionReason::UnclassifiedPayload, redactions);
            PutString(object, "createdAtUtc", record.createdAtUtc);
            return object;
        }

        JsonValue WorkRequestDocument(WorkRequestStorageRecord const& record, std::size_t& redactions)
        {
            JsonValue object = JsonValue::Object();
            PutString(object, "workRequestId", record.workRequestId);
            PutString(object, "projectId", record.projectId);
            PutString(object, "contributionId", record.contributionId);
            PutString(object, "operationId", record.operationId);
            PutString(object, "idempotencyKey", record.idempotencyKey);
            PutUInt(object, "approvedEpoch", record.approvedEpoch);
            PutString(object, "contextDigest", record.contextDigest);
            PutRedacted(object, "normalizedScope", RedactionReason::FreeFormText, redactions);
            PutString(object, "requirementIdsJson", record.requirementIdsJson);
            PutString(object, "decisionIdsJson", record.decisionIdsJson);
            PutString(object, "status", record.status);
            PutString(object, "authorizationCommandId", record.authorizationCommandId);
            PutString(object, "policyRuleId", record.policyRuleId);
            PutString(object, "blockReasonEn", record.blockReasonEn);
            PutString(object, "recordDigest", record.recordDigest);
            PutString(object, "createdAtUtc", record.createdAtUtc);
            PutString(object, "updatedAtUtc", record.updatedAtUtc);
            return object;
        }

        JsonValue ContributionDocument(ScopedContribution const& scoped, std::string const& projectId,
            std::size_t& redactions, std::size_t& foreignRecords)
        {
            JsonValue object = JsonValue::Object();
            PutString(object, "projectId", projectId);
            PutString(object, "submissionId", scoped.contribution.submissionId);
            PutRedacted(object, "body", RedactionReason::FreeFormText, redactions);
            PutString(object, "createdAt", scoped.contribution.createdAt);
            PutBool(object, "isControlOnly", scoped.contribution.isControlOnly);

            std::vector<AttachmentRecord const*> attachments;
            for (auto const& attachment : scoped.contribution.attachments)
            {
                if (attachment.projectId != projectId)
                {
                    ++foreignRecords;
                    continue;
                }
                attachments.push_back(&attachment);
            }
            std::sort(attachments.begin(), attachments.end(),
                [](AttachmentRecord const* left, AttachmentRecord const* right) { return left->id < right->id; });

            JsonValue attachmentArray = JsonValue::Array();
            for (AttachmentRecord const* attachment : attachments)
            {
                attachmentArray.Push(AttachmentDocument(*attachment, redactions));
            }
            object.Add("attachments", std::move(attachmentArray));
            return object;
        }

        JsonValue EngineeringRequestDocument(EngineeringRequestStorageRecord const& record,
            std::string const& projectId, std::size_t& redactions, std::size_t& foreignRecords)
        {
            JsonValue object = JsonValue::Object();
            PutString(object, "requestId", record.requestId);
            PutString(object, "projectId", record.projectId);
            PutString(object, "idempotencyKey", record.idempotencyKey);
            PutInt(object, "currentStep", record.currentStep);
            PutRedacted(object, "payloadJson", RedactionReason::UnclassifiedPayload, redactions);

            if (record.requestContext.has_value())
            {
                RequestContextSnapshotRow const& context = *record.requestContext;
                if (context.projectId != projectId)
                {
                    ++foreignRecords;
                }
                else
                {
                    JsonValue contextValue = JsonValue::Object();
                    PutString(contextValue, "snapshotId", context.snapshotId);
                    PutString(contextValue, "requestId", context.requestId);
                    PutString(contextValue, "projectId", context.projectId);
                    PutUInt(contextValue, "approvedEpoch", context.approvedEpoch);
                    PutRedacted(contextValue, "requestText", RedactionReason::FreeFormText, redactions);
                    PutString(contextValue, "attachmentDigestsJson", context.attachmentDigestsJson);
                    PutString(contextValue, "contextDigest", context.contextDigest);
                    PutString(contextValue, "createdAtUtc", context.createdAtUtc);
                    object.Add("requestContext", std::move(contextValue));
                }
            }

            std::vector<CliIntakeRow const*> intakes;
            for (auto const& intake : record.intakes)
            {
                if (intake.projectId != projectId)
                {
                    ++foreignRecords;
                    continue;
                }
                intakes.push_back(&intake);
            }
            std::sort(intakes.begin(), intakes.end(),
                [](CliIntakeRow const* left, CliIntakeRow const* right) { return left->intakeId < right->intakeId; });
            JsonValue intakeArray = JsonValue::Array();
            for (CliIntakeRow const* intake : intakes)
            {
                JsonValue intakeValue = JsonValue::Object();
                PutString(intakeValue, "intakeId", intake->intakeId);
                PutString(intakeValue, "requestId", intake->requestId);
                PutString(intakeValue, "projectId", intake->projectId);
                PutString(intakeValue, "cliKey", intake->cliKey);
                PutString(intakeValue, "sessionId", intake->sessionId);
                PutString(intakeValue, "snapshotId", intake->snapshotId);
                PutString(intakeValue, "contextDigest", intake->contextDigest);
                PutString(intakeValue, "intakeDigest", intake->intakeDigest);
                PutRedacted(intakeValue, "payloadJson", RedactionReason::UnclassifiedPayload, redactions);
                PutString(intakeValue, "submittedAtUtc", intake->submittedAtUtc);
                intakeArray.Push(std::move(intakeValue));
            }
            object.Add("intakes", std::move(intakeArray));

            std::vector<MaterialQuestionRow const*> questions;
            for (auto const& question : record.questions)
            {
                if (question.projectId != projectId)
                {
                    ++foreignRecords;
                    continue;
                }
                questions.push_back(&question);
            }
            std::sort(questions.begin(), questions.end(),
                [](MaterialQuestionRow const* left, MaterialQuestionRow const* right) { return left->questionId < right->questionId; });
            JsonValue questionArray = JsonValue::Array();
            for (MaterialQuestionRow const* question : questions)
            {
                JsonValue questionValue = JsonValue::Object();
                PutString(questionValue, "questionId", question->questionId);
                PutString(questionValue, "requestId", question->requestId);
                PutString(questionValue, "projectId", question->projectId);
                PutString(questionValue, "questionTextEn", question->questionTextEn);
                PutString(questionValue, "raisedByClisJson", question->raisedByClisJson);
                PutBool(questionValue, "resolved", question->resolved);
                PutBool(questionValue, "timedOut", question->timedOut);
                PutString(questionValue, "answerContributionId", question->answerContributionId);
                PutRedacted(questionValue, "answerText", RedactionReason::FreeFormText, redactions);
                PutString(questionValue, "resolvedAtUtc", question->resolvedAtUtc);
                questionArray.Push(std::move(questionValue));
            }
            object.Add("questions", std::move(questionArray));

            if (record.graphRevision.has_value())
            {
                PlanGraphRevisionRow const& graph = *record.graphRevision;
                if (graph.projectId != projectId)
                {
                    ++foreignRecords;
                }
                else
                {
                    JsonValue graphValue = JsonValue::Object();
                    PutString(graphValue, "graphId", graph.graphId);
                    PutString(graphValue, "projectId", graph.projectId);
                    PutString(graphValue, "requestId", graph.requestId);
                    PutUInt(graphValue, "approvedEpoch", graph.approvedEpoch);
                    PutUInt(graphValue, "graphRevision", graph.graphRevision);
                    PutString(graphValue, "planningSnapshotDigest", graph.planningSnapshotDigest);
                    PutString(graphValue, "graphDigest", graph.graphDigest);
                    PutString(graphValue, "createdAtUtc", graph.createdAtUtc);

                    std::vector<TaskContractDraftRow const*> contracts;
                    for (auto const& contract : graph.taskContracts)
                    {
                        if (contract.projectId != projectId)
                        {
                            ++foreignRecords;
                            continue;
                        }
                        contracts.push_back(&contract);
                    }
                    std::sort(contracts.begin(), contracts.end(),
                        [](TaskContractDraftRow const* left, TaskContractDraftRow const* right) { return left->taskId < right->taskId; });
                    JsonValue contractArray = JsonValue::Array();
                    for (TaskContractDraftRow const* contract : contracts)
                    {
                        JsonValue contractValue = JsonValue::Object();
                        PutString(contractValue, "taskId", contract->taskId);
                        PutString(contractValue, "graphId", contract->graphId);
                        PutString(contractValue, "projectId", contract->projectId);
                        PutString(contractValue, "requestId", contract->requestId);
                        PutUInt(contractValue, "approvedEpoch", contract->approvedEpoch);
                        PutUInt(contractValue, "graphRevision", contract->graphRevision);
                        PutString(contractValue, "planningSnapshotDigest", contract->planningSnapshotDigest);
                        PutString(contractValue, "titleEn", contract->titleEn);
                        PutString(contractValue, "scopeEn", contract->scopeEn);
                        PutString(contractValue, "assignedCli", contract->assignedCli);
                        PutString(contractValue, "contractDigest", contract->contractDigest);
                        PutRedacted(contractValue, "payloadJson", RedactionReason::UnclassifiedPayload, redactions);
                        contractArray.Push(std::move(contractValue));
                    }
                    graphValue.Add("taskContracts", std::move(contractArray));
                    object.Add("graphRevision", std::move(graphValue));
                }
            }

            return object;
        }

        // ------------------------------------------------------------------
        // Section assembly
        // ------------------------------------------------------------------

        struct BuiltSection
        {
            JsonValue document;
            ExportSectionDocument record;
        };

        // Internal, fully-expected failure. It is caught in AssembleExport and
        // translated into a registered refusal code; nothing escapes to the
        // caller as an exception.
        struct ExportFailure
        {
            std::string code;
            std::string message;
        };

        std::string CanonicalizeDocument(JsonValue const& value, std::size_t byteBound, std::string_view what)
        {
            std::string text;
            SerializeValue(value, text);
            if (text.size() > byteBound)
            {
                throw ExportFailure{ export_error::SizeLimitExceeded,
                    std::string(what) + " exceeds the configured bound of " + std::to_string(byteBound) + " bytes." };
            }

            canonical::Limits limits;
            limits.maxBytes = byteBound;
            limits.maxDepth = 24;
            // This document is generated here, not received from an agent. The
            // meaningful bound is bytes; the member bound only has to be above
            // the record count, so it is set well above any realistic section.
            limits.maxCollectionMembers = 100000;
            limits.maxStringBytes = byteBound;

            canonical::Result const result = canonical::Canonicalize(text, limits);
            if (!result.ok())
            {
                throw ExportFailure{ export_error::CanonicalizationFailed,
                    std::string(what) + " could not be canonicalized: " + std::string(canonical::ErrorCodeText(result.error)) };
            }
            return result.bytes;
        }

        std::string DigestOf(std::string const& bytes)
        {
            auto const digest = Sha256Hex(bytes);
            if (!digest)
            {
                throw ExportFailure{ export_error::DigestUnavailable,
                    "A SHA-256 digest could not be computed; the export is refused rather than emitting an unverified digest." };
            }
            return *digest;
        }

        template <typename Record>
        SectionCompleteness SourceCompleteness(SourceSection<Record> const& source, std::string& reasonOut)
        {
            if (!source.loaded)
            {
                reasonOut = source.reasonEn.empty()
                    ? std::string("The section was not loaded from the project store.")
                    : source.reasonEn;
                return SectionCompleteness::Missing;
            }
            if (!source.complete)
            {
                reasonOut = source.reasonEn.empty()
                    ? std::string("The section was only partially loaded.")
                    : source.reasonEn;
                return SectionCompleteness::Partial;
            }
            reasonOut.clear();
            return SectionCompleteness::Complete;
        }

        template <typename Record>
        void ValidateSourceSection(SourceSection<Record> const& source, std::string_view sectionName)
        {
            if (!source.loaded && !source.records.empty())
            {
                throw ExportFailure{ export_error::InvalidSourceSection,
                    std::string(sectionName) + " supplies records without declaring the section loaded." };
            }
        }

        std::vector<std::string> OmissionsFor(ExportSection section)
        {
            switch (section)
            {
            case ExportSection::Project:
                return { "The canonical project path and host file identity are withheld." };
            case ExportSection::Contributions:
                return { "Contribution bodies are withheld as free-form text.",
                         "Attachment bytes are not exported; only attachment metadata and digests appear.",
                         "Attachment storage and source paths and free-form attachment diagnostics are withheld." };
            case ExportSection::Tasks:
                return { "Filesystem read, write and forbidden scope paths are withheld." };
            case ExportSection::ValidationVerdicts:
                return { "Validation payload content is withheld; the matrix identity, state and manifest digest remain." };
            case ExportSection::PublicationJournal:
                return { "The journal directory and publication payload content are withheld." };
            case ExportSection::DeliverySummaries:
                return { "Delivery payload content is withheld; the English card title and summary remain." };
            case ExportSection::EvidenceManifests:
                return { "Evidence payload content is withheld; the manifest identity and digest remain." };
            case ExportSection::WorkRequests:
                return { "Free-form normalized scope text is withheld." };
            case ExportSection::EngineeringRequests:
                return { "Request payloads, request text and free-form answers are withheld; structured identities and digests remain." };
            default:
                return {};
            }
        }

        JsonValue SectionDocumentValue(ExportSection section, std::string const& projectId,
            SectionCompleteness completeness, std::string const& reason,
            JsonValue records, std::size_t recordCount, std::size_t foreignRecords,
            std::size_t redactedFields, std::vector<std::string> const& omissions)
        {
            JsonValue value = JsonValue::Object();
            PutString(value, "completeness", CompletenessName(completeness));
            PutString(value, "completenessReasonEn", reason);
            PutUInt(value, "foreignRecordsExcluded", foreignRecords);
            PutStringArray(value, "omissionsEn", omissions);
            PutString(value, "projectId", projectId);
            value.Add("records", std::move(records));
            PutUInt(value, "recordCount", recordCount);
            PutUInt(value, "redactedFields", redactedFields);
            PutString(value, "section", ExportSectionName(section));
            return value;
        }

        void FinishSection(BuiltSection& built, ExportRequest const& request, std::size_t& totalRedactions)
        {
            built.record.documentJson = CanonicalizeDocument(
                built.document, request.maxSectionBytes, ExportSectionName(built.record.section));
            built.record.documentSha256 = DigestOf(built.record.documentJson);
            totalRedactions += built.record.redactedFields;
        }

        // The common case: a record type that carries its own projectId.
        template <typename Record, typename IdentityFn, typename VersionFn, typename DocumentFn>
        BuiltSection BuildScopedSection(ExportSection section, ExportRequest const& request,
            SourceSection<Record> const& source, IdentityFn identity, VersionFn version,
            DocumentFn document, std::vector<std::string> omissions, std::size_t& totalRedactions)
        {
            ValidateSourceSection(source, ExportSectionName(section));

            BuiltSection built;
            built.record.section = section;
            built.record.completeness = SourceCompleteness(source, built.record.reasonEn);
            built.record.omissionsEn = std::move(omissions);

            std::vector<Record const*> kept;
            for (auto const& record : source.records)
            {
                if (record.projectId != request.projectId)
                {
                    ++built.record.foreignRecordsExcluded;
                    continue;
                }
                kept.push_back(&record);
            }
            std::sort(kept.begin(), kept.end(),
                [&](Record const* left, Record const* right) { return identity(*left) < identity(*right); });

            JsonValue records = JsonValue::Array();
            for (Record const* record : kept)
            {
                records.Push(document(*record, built.record.redactedFields));
                built.record.recordIdentities.push_back(SourceRecordIdentity{ identity(*record), version(*record) });
                ++built.record.recordCount;
            }

            built.document = SectionDocumentValue(section, request.projectId, built.record.completeness,
                built.record.reasonEn, std::move(records), built.record.recordCount,
                built.record.foreignRecordsExcluded, built.record.redactedFields, built.record.omissionsEn);
            FinishSection(built, request, totalRedactions);
            return built;
        }

        BuiltSection BuildProjectSection(ExportRequest const& request, SourceSection<ProjectRecord> const& source,
            ProjectRecord const& project, std::size_t& totalRedactions)
        {
            BuiltSection built;
            built.record.section = ExportSection::Project;
            built.record.completeness = SectionCompleteness::Complete;
            built.record.omissionsEn = OmissionsFor(ExportSection::Project);
            built.record.foreignRecordsExcluded = source.records.size() - 1;

            JsonValue records = JsonValue::Array();
            records.Push(ProjectDocument(project, built.record.redactedFields));
            built.record.recordIdentities.push_back(SourceRecordIdentity{ project.id, std::to_string(project.version) });
            built.record.recordCount = 1;

            built.document = SectionDocumentValue(ExportSection::Project, request.projectId,
                built.record.completeness, built.record.reasonEn, std::move(records),
                built.record.recordCount, built.record.foreignRecordsExcluded,
                built.record.redactedFields, built.record.omissionsEn);
            FinishSection(built, request, totalRedactions);
            return built;
        }

        BuiltSection BuildContributionSection(ExportRequest const& request,
            SourceSection<ScopedContribution> const& source, std::size_t& totalRedactions)
        {
            ValidateSourceSection(source, ExportSectionName(ExportSection::Contributions));

            BuiltSection built;
            built.record.section = ExportSection::Contributions;
            built.record.completeness = SourceCompleteness(source, built.record.reasonEn);
            built.record.omissionsEn = OmissionsFor(ExportSection::Contributions);

            std::vector<ScopedContribution const*> kept;
            for (auto const& scoped : source.records)
            {
                // Contribution has no project field of its own; the caller's
                // stated scope is the only admissible attribution, and a row
                // without one is excluded rather than guessed at.
                if (scoped.projectId != request.projectId)
                {
                    ++built.record.foreignRecordsExcluded;
                    continue;
                }
                kept.push_back(&scoped);
            }
            std::sort(kept.begin(), kept.end(),
                [](ScopedContribution const* left, ScopedContribution const* right)
                {
                    return left->contribution.submissionId < right->contribution.submissionId;
                });

            JsonValue records = JsonValue::Array();
            for (ScopedContribution const* scoped : kept)
            {
                records.Push(ContributionDocument(*scoped, request.projectId,
                    built.record.redactedFields, built.record.foreignRecordsExcluded));
                // Contribution declares no version field.
                built.record.recordIdentities.push_back(SourceRecordIdentity{ scoped->contribution.submissionId, {} });
                ++built.record.recordCount;
            }

            built.document = SectionDocumentValue(ExportSection::Contributions, request.projectId,
                built.record.completeness, built.record.reasonEn, std::move(records),
                built.record.recordCount, built.record.foreignRecordsExcluded,
                built.record.redactedFields, built.record.omissionsEn);
            FinishSection(built, request, totalRedactions);
            return built;
        }

        BuiltSection BuildEngineeringRequestSection(ExportRequest const& request,
            SourceSection<EngineeringRequestStorageRecord> const& source, std::size_t& totalRedactions)
        {
            ValidateSourceSection(source, ExportSectionName(ExportSection::EngineeringRequests));

            BuiltSection built;
            built.record.section = ExportSection::EngineeringRequests;
            built.record.completeness = SourceCompleteness(source, built.record.reasonEn);
            built.record.omissionsEn = OmissionsFor(ExportSection::EngineeringRequests);

            std::vector<EngineeringRequestStorageRecord const*> kept;
            for (auto const& record : source.records)
            {
                if (record.projectId != request.projectId)
                {
                    ++built.record.foreignRecordsExcluded;
                    continue;
                }
                kept.push_back(&record);
            }
            std::sort(kept.begin(), kept.end(),
                [](EngineeringRequestStorageRecord const* left, EngineeringRequestStorageRecord const* right)
                {
                    return left->requestId < right->requestId;
                });

            JsonValue records = JsonValue::Array();
            for (EngineeringRequestStorageRecord const* record : kept)
            {
                records.Push(EngineeringRequestDocument(*record, request.projectId,
                    built.record.redactedFields, built.record.foreignRecordsExcluded));
                built.record.recordIdentities.push_back(SourceRecordIdentity{
                    record->requestId, std::to_string(record->currentStep) });
                ++built.record.recordCount;
            }

            built.document = SectionDocumentValue(ExportSection::EngineeringRequests, request.projectId,
                built.record.completeness, built.record.reasonEn, std::move(records),
                built.record.recordCount, built.record.foreignRecordsExcluded,
                built.record.redactedFields, built.record.omissionsEn);
            FinishSection(built, request, totalRedactions);
            return built;
        }

        std::vector<ExportSection> NormalizedSections(std::vector<ExportSection> const& requested)
        {
            std::vector<int> values;
            values.push_back(static_cast<int>(ExportSection::Project));
            for (ExportSection section : requested)
            {
                int const value = static_cast<int>(section);
                if (value < 0 || value >= static_cast<int>(kSectionNames.size()))
                {
                    throw ExportFailure{ export_error::InvalidRequest,
                        "The export request names a section outside the registered set." };
                }
                values.push_back(value);
            }
            std::sort(values.begin(), values.end());
            values.erase(std::unique(values.begin(), values.end()), values.end());

            std::vector<ExportSection> result;
            result.reserve(values.size());
            for (int value : values)
            {
                result.push_back(static_cast<ExportSection>(value));
            }
            return result;
        }

        void ValidateRequest(ExportRequest const& request)
        {
            if (request.projectId.empty())
            {
                throw ExportFailure{ export_error::InvalidRequest,
                    "The export request must name a project id." };
            }
            if (!request.requestedAtUtc.empty() && !canonical::IsCanonicalUtcTimestamp(request.requestedAtUtc))
            {
                throw ExportFailure{ export_error::InvalidRequest,
                    "requestedAtUtc must be a canonical UTC timestamp (YYYY-MM-DDTHH:MM:SS.mmmZ)." };
            }
            if (request.maxBundleBytes == 0 || request.maxSectionBytes == 0 || request.maxFileBytes == 0)
            {
                throw ExportFailure{ export_error::InvalidRequest,
                    "Every export size bound must be non-zero." };
            }
        }

        ProjectRecord const& ValidateProject(ExportRequest const& request, EvidenceSource const& source)
        {
            if (!source.project.loaded)
            {
                throw ExportFailure{ export_error::ProjectNotFound,
                    "The project record was not loaded; an export cannot establish project identity without it." };
            }
            if (!source.project.complete)
            {
                throw ExportFailure{ export_error::InvalidSourceSection,
                    "A project identity record cannot be partial." };
            }

            std::vector<ProjectRecord const*> matches;
            for (auto const& record : source.project.records)
            {
                if (record.id == request.projectId)
                {
                    matches.push_back(&record);
                }
            }
            if (matches.empty())
            {
                throw ExportFailure{ export_error::ProjectNotFound,
                    "No loaded project record matches the requested project id." };
            }
            if (matches.size() > 1)
            {
                throw ExportFailure{ export_error::ProjectIdentityMismatch,
                    "More than one loaded project record matches the requested project id." };
            }
            if (!request.projectDomainId.empty() && matches.front()->domainId != request.projectDomainId)
            {
                throw ExportFailure{ export_error::ProjectIdentityMismatch,
                    "The loaded project record belongs to a different project domain." };
            }
            return *matches.front();
        }

        // ------------------------------------------------------------------
        // Destination observation for the writer
        // ------------------------------------------------------------------

        std::string PathText(std::filesystem::path const& path)
        {
            try
            {
#if defined(__cpp_char8_t)
                auto const utf8 = path.u8string();
                std::string text;
                text.reserve(utf8.size());
                for (char8_t unit : utf8)
                {
                    text.push_back(static_cast<char>(unit));
                }
                return text;
#else
                return path.u8string();
#endif
            }
            catch (...)
            {
                return std::string("<unprintable path>");
            }
        }

        struct FileObservation
        {
            // True only when every property was actually observed. An
            // unobservable path is never reported as absent.
            bool observed{ false };
            bool exists{ false };
            std::uint64_t size{ 0 };
            std::string sha256;
            std::string errorEn;
        };

        FileObservation ObserveFile(std::filesystem::path const& path)
        {
            FileObservation observation;
            std::error_code error;
            bool const exists = std::filesystem::exists(path, error);
            if (error)
            {
                observation.errorEn = "The path could not be inspected: " + error.message();
                return observation;
            }
            if (!exists)
            {
                observation.observed = true;
                observation.exists = false;
                return observation;
            }

            bool const regular = std::filesystem::is_regular_file(path, error);
            if (error)
            {
                observation.errorEn = "The path could not be inspected: " + error.message();
                return observation;
            }
            if (!regular)
            {
                observation.errorEn = "The path exists but is not a regular file.";
                return observation;
            }

            std::uintmax_t const size = std::filesystem::file_size(path, error);
            if (error)
            {
                observation.errorEn = "The file size could not be read: " + error.message();
                return observation;
            }

            auto const digest = Sha256HexFile(path);
            if (!digest)
            {
                observation.errorEn = "The file could not be hashed.";
                return observation;
            }

            observation.observed = true;
            observation.exists = true;
            observation.size = static_cast<std::uint64_t>(size);
            observation.sha256 = *digest;
            return observation;
        }

        bool ExpectationSatisfied(FileObservation const& observation,
            DestinationExpectation const& expectation, std::string& failureCode, std::string& failureEn)
        {
            if (expectation.mode == DestinationExpectation::Mode::MustNotExist)
            {
                if (observation.exists)
                {
                    failureCode = export_error::DestinationExists;
                    failureEn = "The destination already exists and the request did not authorize replacing it.";
                    return false;
                }
                return true;
            }

            if (!observation.exists)
            {
                failureCode = export_error::DestinationMissing;
                failureEn = "The destination the caller observed no longer exists.";
                return false;
            }
            if (observation.size != expectation.observedSize ||
                observation.sha256 != expectation.observedSha256)
            {
                failureCode = export_error::DestinationChanged;
                failureEn = "The destination changed after the caller observed it; it was not overwritten.";
                return false;
            }
            return true;
        }
    }

    // ----------------------------------------------------------------------
    // Public vocabulary
    // ----------------------------------------------------------------------

    std::string_view ExportSectionName(ExportSection section) noexcept
    {
        for (auto const& entry : kSectionNames)
        {
            if (entry.section == section)
            {
                return entry.name;
            }
        }
        return "UNKNOWN";
    }

    std::optional<ExportSection> ExportSectionFromName(std::string_view name) noexcept
    {
        for (auto const& entry : kSectionNames)
        {
            if (name == std::string_view(entry.name))
            {
                return entry.section;
            }
        }
        return std::nullopt;
    }

    std::vector<ExportSection> AllExportSections()
    {
        std::vector<ExportSection> sections;
        sections.reserve(kSectionNames.size());
        for (auto const& entry : kSectionNames)
        {
            sections.push_back(entry.section);
        }
        return sections;
    }

    std::string_view CompletenessName(SectionCompleteness completeness) noexcept
    {
        for (auto const& entry : kCompletenessNames)
        {
            if (entry.completeness == completeness)
            {
                return entry.name;
            }
        }
        return "UNKNOWN";
    }

    std::string_view RedactionReasonCode(RedactionReason reason) noexcept
    {
        for (auto const& entry : kRedactions)
        {
            if (entry.reason == reason)
            {
                return entry.code;
            }
        }
        return "UNKNOWN";
    }

    std::string_view RedactionReasonText(RedactionReason reason) noexcept
    {
        for (auto const& entry : kRedactions)
        {
            if (entry.reason == reason)
            {
                return entry.text;
            }
        }
        return "the field is not exported";
    }

    std::string RedactionMarker(RedactionReason reason)
    {
        return std::string("[REDACTED: ") + std::string(RedactionReasonText(reason)) + "]";
    }

    std::vector<RedactionReason> AllRedactionReasons()
    {
        std::vector<RedactionReason> reasons;
        reasons.reserve(kRedactions.size());
        for (auto const& entry : kRedactions)
        {
            reasons.push_back(entry.reason);
        }
        return reasons;
    }

    // ----------------------------------------------------------------------
    // Bundle assembly
    // ----------------------------------------------------------------------

    ExportResult AssembleExport(ExportRequest const& request, EvidenceSource const& source)
    {
        ExportResult result;
        try
        {
            ValidateRequest(request);
            ProjectRecord const& project = ValidateProject(request, source);

            std::vector<ExportSection> const order = NormalizedSections(request.sections);
            std::vector<BuiltSection> built;
            std::size_t totalRedactions = 0;

            for (ExportSection section : order)
            {
                switch (section)
                {
                case ExportSection::Project:
                    built.push_back(BuildProjectSection(request, source.project, project, totalRedactions));
                    break;
                case ExportSection::Requirements:
                    built.push_back(BuildScopedSection(section, request, source.requirements,
                        [](RequirementStorageRecord const& record) { return record.requirementId; },
                        [](RequirementStorageRecord const& record) { return std::to_string(record.version); },
                        RequirementDocument, OmissionsFor(section), totalRedactions));
                    break;
                case ExportSection::Decisions:
                    built.push_back(BuildScopedSection(section, request, source.decisions,
                        [](DecisionStorageRecord const& record) { return record.decisionId; },
                        [](DecisionStorageRecord const& record) { return std::to_string(record.version); },
                        DecisionDocument, OmissionsFor(section), totalRedactions));
                    break;
                case ExportSection::Contributions:
                    built.push_back(BuildContributionSection(request, source.contributions, totalRedactions));
                    break;
                case ExportSection::CouncilDecisionPoints:
                    built.push_back(BuildScopedSection(section, request, source.councilDecisionPoints,
                        [](CouncilDecisionPointStorageRecord const& record) { return record.decisionPointId; },
                        [](CouncilDecisionPointStorageRecord const&) { return std::string(); },
                        CouncilDecisionPointDocument, OmissionsFor(section), totalRedactions));
                    break;
                case ExportSection::Tasks:
                    built.push_back(BuildScopedSection(section, request, source.tasks,
                        [](TaskRecord const& record) { return record.taskId; },
                        [](TaskRecord const& record) { return std::to_string(record.recordVersion); },
                        TaskDocument, OmissionsFor(section), totalRedactions));
                    break;
                case ExportSection::Leases:
                    built.push_back(BuildScopedSection(section, request, source.leases,
                        [](LeaseRecord const& record) { return record.leaseId; },
                        [](LeaseRecord const& record) { return std::to_string(record.recordVersion); },
                        LeaseDocument, OmissionsFor(section), totalRedactions));
                    break;
                case ExportSection::ValidationVerdicts:
                    built.push_back(BuildScopedSection(section, request, source.validationVerdicts,
                        [](ValidationVerdictStorageRecord const& record) { return record.matrixId; },
                        [](ValidationVerdictStorageRecord const&) { return std::string(); },
                        ValidationVerdictDocument, OmissionsFor(section), totalRedactions));
                    break;
                case ExportSection::PublicationJournal:
                    built.push_back(BuildScopedSection(section, request, source.publicationJournal,
                        [](PublicationJournalStorageRecord const& record) { return record.publicationId; },
                        [](PublicationJournalStorageRecord const& record) { return std::to_string(record.fencingVersion); },
                        PublicationJournalDocument, OmissionsFor(section), totalRedactions));
                    break;
                case ExportSection::DeliverySummaries:
                    built.push_back(BuildScopedSection(section, request, source.deliverySummaries,
                        [](DeliverySummaryStorageRecord const& record) { return record.summaryId; },
                        [](DeliverySummaryStorageRecord const&) { return std::string(); },
                        DeliverySummaryDocument, OmissionsFor(section), totalRedactions));
                    break;
                case ExportSection::EvidenceManifests:
                    built.push_back(BuildScopedSection(section, request, source.evidenceManifests,
                        [](EvidenceManifestStorageRecord const& record) { return record.manifestId; },
                        [](EvidenceManifestStorageRecord const& record) { return std::to_string(record.fencingVersion); },
                        EvidenceManifestDocument, OmissionsFor(section), totalRedactions));
                    break;
                case ExportSection::WorkRequests:
                    built.push_back(BuildScopedSection(section, request, source.workRequests,
                        [](WorkRequestStorageRecord const& record) { return record.workRequestId; },
                        [](WorkRequestStorageRecord const&) { return std::string(); },
                        WorkRequestDocument, OmissionsFor(section), totalRedactions));
                    break;
                case ExportSection::EngineeringRequests:
                    built.push_back(BuildEngineeringRequestSection(request, source.engineeringRequests, totalRedactions));
                    break;
                }
            }

            // Certification is a statement about completeness only. Redaction
            // is declared policy and is reported beside it, never hidden.
            bool certified = true;
            std::string incomplete;
            for (auto const& section : built)
            {
                if (section.record.completeness == SectionCompleteness::Complete)
                {
                    continue;
                }
                certified = false;
                if (!incomplete.empty())
                {
                    incomplete += "; ";
                }
                incomplete += std::string(ExportSectionName(section.record.section)) +
                    " (" + std::string(CompletenessName(section.record.completeness)) + ": " +
                    section.record.reasonEn + ")";
            }
            std::string const certificationReason = certified
                ? std::string("Every requested section is complete.")
                : "Evidence is incomplete: " + incomplete;

            // -------------------- manifest --------------------
            JsonValue manifest = JsonValue::Object();
            PutString(manifest, "schema", kManifestSchema);
            PutString(manifest, "formatVersion", kFormatVersion);

            JsonValue projectValue = JsonValue::Object();
            PutString(projectValue, "id", project.id);
            PutString(projectValue, "displayName", project.displayName);
            PutString(projectValue, "domainId", project.domainId);
            PutUInt(projectValue, "approvedEpoch", project.approvedEpoch);
            PutString(projectValue, "closureStatus", project.closureStatus);
            manifest.Add("project", std::move(projectValue));

            PutString(manifest, "requestedAtUtc", request.requestedAtUtc);

            JsonValue requestedNames = JsonValue::Array();
            for (ExportSection section : order)
            {
                requestedNames.Push(JsonValue::String(std::string(ExportSectionName(section))));
            }
            manifest.Add("requestedSections", std::move(requestedNames));

            JsonValue notRequestedNames = JsonValue::Array();
            for (ExportSection section : AllExportSections())
            {
                if (std::find(order.begin(), order.end(), section) == order.end())
                {
                    notRequestedNames.Push(JsonValue::String(std::string(ExportSectionName(section))));
                }
            }
            manifest.Add("notRequestedSections", std::move(notRequestedNames));

            JsonValue sectionEntries = JsonValue::Array();
            for (auto const& section : built)
            {
                JsonValue entry = JsonValue::Object();
                PutString(entry, "section", ExportSectionName(section.record.section));
                PutString(entry, "completeness", CompletenessName(section.record.completeness));
                PutString(entry, "completenessReasonEn", section.record.reasonEn);
                PutUInt(entry, "recordCount", section.record.recordCount);
                PutUInt(entry, "foreignRecordsExcluded", section.record.foreignRecordsExcluded);
                PutUInt(entry, "redactedFields", section.record.redactedFields);
                PutString(entry, "documentSha256", section.record.documentSha256);
                PutStringArray(entry, "omissionsEn", section.record.omissionsEn);

                JsonValue identities = JsonValue::Array();
                for (auto const& identity : section.record.recordIdentities)
                {
                    JsonValue identityValue = JsonValue::Object();
                    PutString(identityValue, "id", identity.id);
                    PutString(identityValue, "version", identity.version);
                    identities.Push(std::move(identityValue));
                }
                entry.Add("recordIdentities", std::move(identities));
                sectionEntries.Push(std::move(entry));
            }
            manifest.Add("sections", std::move(sectionEntries));

            PutUInt(manifest, "redactedFieldCount", totalRedactions);

            JsonValue policy = JsonValue::Object();
            for (RedactionReason reason : AllRedactionReasons())
            {
                policy.Add(std::string(RedactionReasonCode(reason)),
                    JsonValue::String(std::string(RedactionReasonText(reason))));
            }
            manifest.Add("redactionPolicy", std::move(policy));

            PutStringArray(manifest, "knownOmissionsEn", {
                "Records belonging to another project are excluded from every section.",
                "CLI configuration, credentials, authentication material and raw CLI transcripts are never read or exported.",
                "Private agent reasoning and unclassified payload content are withheld.",
                "Attachment bytes are not exported; only attachment metadata and digests appear.",
                "Local filesystem paths and host file identities are withheld.",
                "Sections that were not requested are listed but not exported." });

            PutString(manifest, "recordIdentityVersionNoteEn",
                "An empty version means the owner record type declares no version field; the section document digest still binds the exact content.");
            PutBool(manifest, "certified", certified);
            PutString(manifest, "certificationReasonEn", certificationReason);

            // -------------------- bundle --------------------
            JsonValue bundleValue = JsonValue::Object();
            PutString(bundleValue, "schema", kBundleSchema);
            PutString(bundleValue, "formatVersion", kFormatVersion);
            bundleValue.Add("manifest", manifest);

            JsonValue bundleSections = JsonValue::Array();
            for (auto const& section : built)
            {
                JsonValue entry = JsonValue::Object();
                PutString(entry, "section", ExportSectionName(section.record.section));
                PutString(entry, "documentSha256", section.record.documentSha256);
                entry.Add("document", section.document);
                bundleSections.Push(std::move(entry));
            }
            bundleValue.Add("sections", std::move(bundleSections));

            result.bundle.manifestJson = CanonicalizeDocument(manifest, request.maxBundleBytes, "The export manifest");
            result.bundle.bundleJson = CanonicalizeDocument(bundleValue, request.maxBundleBytes, "The export bundle");
            result.bundle.bundleSha256 = DigestOf(result.bundle.bundleJson);
            result.bundle.certified = certified;
            result.bundle.certificationReasonEn = certificationReason;
            for (auto& section : built)
            {
                result.bundle.sections.push_back(std::move(section.record));
            }
            result.ok = true;
        }
        catch (ExportFailure const& failure)
        {
            // Fail closed: a partial bundle is never returned as a result.
            result = ExportResult{};
            result.errorCode = failure.code;
            result.errorEn = failure.message;
        }
        return result;
    }

    // ----------------------------------------------------------------------
    // Bounded, atomic destination writer
    // ----------------------------------------------------------------------

    WriteOutcome WriteExportBundle(ExportBundle const& bundle, ExportRequest const& request,
        DestinationExpectation const& expectation, WriteHooks const& hooks)
    {
        WriteOutcome outcome;

        if (request.destination != ExportDestination::WriteFile)
        {
            outcome.errorCode = export_error::DestinationNotDecided;
            outcome.errorEn = "The export request did not authorize writing to a destination.";
            return outcome;
        }
        if (request.destinationPath.empty())
        {
            outcome.errorCode = export_error::DestinationPathRequired;
            outcome.errorEn = "The export request authorized a write but named no destination path.";
            return outcome;
        }
        if (bundle.bundleJson.empty() || bundle.bundleSha256.empty())
        {
            outcome.errorCode = export_error::BundleNotAssembled;
            outcome.errorEn = "The bundle has no serialized bytes; assemble it before writing.";
            return outcome;
        }

        // Recompute the digest: the supplied one is a claim to check, never
        // the source of truth for what gets written.
        auto const computed = Sha256Hex(bundle.bundleJson);
        if (!computed)
        {
            outcome.errorCode = export_error::DigestUnavailable;
            outcome.errorEn = "The bundle digest could not be recomputed; refusing to write an unverified file.";
            return outcome;
        }
        if (*computed != bundle.bundleSha256)
        {
            outcome.errorCode = export_error::BundleDigestMismatch;
            outcome.errorEn = "The bundle bytes do not match the supplied digest; the bundle was modified after assembly.";
            return outcome;
        }
        std::string const expectedDigest = *computed;
        std::uint64_t const expectedSize = static_cast<std::uint64_t>(bundle.bundleJson.size());

        if (bundle.bundleJson.size() > request.maxFileBytes)
        {
            outcome.errorCode = export_error::SizeLimitExceeded;
            outcome.errorEn = "The bundle is larger than the configured per-file bound.";
            return outcome;
        }

        std::filesystem::path const destination = request.destinationPath;
        outcome.destinationPath = destination;

        std::filesystem::path const parent = destination.has_parent_path()
            ? destination.parent_path()
            : std::filesystem::path(".");
        std::error_code error;
        if (!std::filesystem::is_directory(parent, error) || error)
        {
            outcome.errorCode = export_error::DestinationUnavailable;
            outcome.errorEn = "The destination directory is not available: " + PathText(parent);
            return outcome;
        }

        FileObservation const before = ObserveFile(destination);
        if (!before.observed)
        {
            outcome.errorCode = export_error::DestinationUnavailable;
            outcome.errorEn = before.errorEn;
            return outcome;
        }
        {
            std::string code;
            std::string message;
            if (!ExpectationSatisfied(before, expectation, code, message))
            {
                outcome.errorCode = code;
                outcome.errorEn = message;
                return outcome;
            }
        }

        std::filesystem::path staging = destination;
        staging += ".mayasaba-partial";
        bool const stagingExists = std::filesystem::exists(staging, error);
        if (error)
        {
            outcome.errorCode = export_error::DestinationUnavailable;
            outcome.errorEn = "The staging path could not be inspected: " + error.message();
            return outcome;
        }
        if (stagingExists)
        {
            outcome.errorCode = export_error::StagingFileExists;
            outcome.errorEn = "A previous staging file exists at " + PathText(staging) +
                "; inspect or remove it before retrying.";
            return outcome;
        }

        // Stage a sibling on the same volume so the final rename is atomic.
        {
            std::ofstream stream(staging, std::ios::binary | std::ios::trunc);
            if (!stream)
            {
                outcome.errorCode = export_error::StagingOpenFailed;
                outcome.errorEn = "The staging file could not be created at " + PathText(staging) + ".";
                return outcome;
            }
            stream.write(bundle.bundleJson.data(), static_cast<std::streamsize>(bundle.bundleJson.size()));
            stream.flush();
            bool const wrote = stream.good();
            stream.close();
            if (!wrote || stream.fail())
            {
                std::error_code cleanup;
                std::filesystem::remove(staging, cleanup);
                outcome.errorCode = export_error::StagingWriteFailed;
                outcome.errorEn = "The bundle could not be written completely to the staging file; nothing was published.";
                return outcome;
            }
        }

        FileObservation const staged = ObserveFile(staging);
        if (!staged.observed || !staged.exists || staged.size != expectedSize || staged.sha256 != expectedDigest)
        {
            std::error_code cleanup;
            std::filesystem::remove(staging, cleanup);
            outcome.errorCode = export_error::StagingVerifyFailed;
            outcome.errorEn = "The staged bytes did not verify against the bundle digest; nothing was published.";
            return outcome;
        }

        if (hooks.beforeRename)
        {
            try
            {
                hooks.beforeRename();
            }
            catch (std::exception const& exception)
            {
                std::error_code cleanup;
                std::filesystem::remove(staging, cleanup);
                outcome.errorCode = export_error::WriteInterrupted;
                outcome.errorEn = std::string("The write was interrupted before publication: ") + exception.what();
                return outcome;
            }
            catch (...)
            {
                std::error_code cleanup;
                std::filesystem::remove(staging, cleanup);
                outcome.errorCode = export_error::WriteInterrupted;
                outcome.errorEn = "The write was interrupted before publication.";
                return outcome;
            }
        }

        // Re-check the destination immediately before the irreversible step.
        FileObservation const after = ObserveFile(destination);
        if (!after.observed)
        {
            std::error_code cleanup;
            std::filesystem::remove(staging, cleanup);
            outcome.errorCode = export_error::DestinationUnavailable;
            outcome.errorEn = after.errorEn;
            return outcome;
        }
        {
            std::string code;
            std::string message;
            if (!ExpectationSatisfied(after, expectation, code, message))
            {
                std::error_code cleanup;
                std::filesystem::remove(staging, cleanup);
                outcome.errorCode = code;
                outcome.errorEn = message;
                return outcome;
            }
        }

        std::error_code renameError;
        std::filesystem::rename(staging, destination, renameError);
        if (renameError)
        {
            // Establish the physical outcome rather than assuming the rename
            // changed nothing.
            std::error_code stagingError;
            bool const stillStaged = std::filesystem::exists(staging, stagingError);
            if (!stagingError && stillStaged)
            {
                std::error_code cleanup;
                std::filesystem::remove(staging, cleanup);
                outcome.errorCode = export_error::RenameFailed;
                outcome.errorEn = "The verified bundle could not be moved into place: " + renameError.message();
                return outcome;
            }

            FileObservation const finalState = ObserveFile(destination);
            if (finalState.observed && finalState.exists &&
                finalState.size == expectedSize && finalState.sha256 == expectedDigest)
            {
                outcome.ok = true;
                outcome.noteEn = "The rename reported '" + renameError.message() +
                    "' but the destination was verified to hold the exact bundle.";
                outcome.writtenSha256 = expectedDigest;
                outcome.writtenBytes = expectedSize;
                return outcome;
            }

            outcome.errorCode = export_error::UnknownPhysicalOutcome;
            outcome.errorEn = "The rename reported '" + renameError.message() +
                "' and its physical outcome could not be established. Inspect " +
                PathText(destination) + " and " + PathText(staging) + " before retrying; nothing was deleted.";
            return outcome;
        }

        FileObservation const published = ObserveFile(destination);
        if (!published.observed || !published.exists ||
            published.size != expectedSize || published.sha256 != expectedDigest)
        {
            outcome.errorCode = export_error::PostWriteVerificationFailed;
            outcome.errorEn = "The published file could not be verified against the bundle digest. "
                "It was not deleted, because another writer may own it now.";
            return outcome;
        }

        outcome.ok = true;
        outcome.writtenSha256 = expectedDigest;
        outcome.writtenBytes = expectedSize;
        return outcome;
    }
}
