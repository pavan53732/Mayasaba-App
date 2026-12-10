// UXE-12 Project Evidence Export - core module tests.
//
// Each group is a statement about observable behaviour of the production
// module, not about a fixture: determinism is proven by re-assembling and by
// permuting input order, isolation by asserting a foreign record's identity is
// absent from the bundle bytes, redaction by asserting the sensitive token is
// absent while its English marker is present, and the writer by inspecting the
// filesystem afterwards.

#include "../Mayasaba/EvidenceExport.h"
#include "../Mayasaba/Sha256Hex.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#define REQUIRE(x) do { if (!(x)) throw std::runtime_error(#x); } while (0)

namespace fs = std::filesystem;
using namespace mayasaba::evidence::exporting;

namespace
{
    char const* const kProjectA = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa";
    char const* const kProjectB = "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb";
    char const* const kDomainA = "11111111-1111-4111-8111-111111111111";
    char const* const kTimestamp = "2026-12-10T10:00:00.000Z";

    bool Contains(std::string const& haystack, std::string const& needle)
    {
        return haystack.find(needle) != std::string::npos;
    }

    mayasaba::ProjectRecord MakeProject(std::string const& id, std::string const& domainId)
    {
        mayasaba::ProjectRecord record;
        record.id = id;
        record.displayName = "Alpha Project";
        record.canonicalPath = "C:/SENSITIVE-PATH-TOKEN/project";
        record.draft = "SENSITIVE-DRAFT-TOKEN";
        record.closed = false;
        record.version = 7;
        record.lastOpenedAt = kTimestamp;
        record.filesystemIdentity = "SENSITIVE-FILEID-TOKEN";
        record.domainId = domainId;
        record.approvedEpoch = 4;
        record.closureStatus = "OPEN";
        record.admissionFenceGeneration = 2;
        return record;
    }

    mayasaba::RequirementStorageRecord MakeRequirement(std::string const& projectId, std::string const& id)
    {
        mayasaba::RequirementStorageRecord record;
        record.requirementId = id;
        record.projectId = projectId;
        record.version = 3;
        record.approvedEpoch = 4;
        record.contextDigest = "context-" + id;
        record.sourceContributionId = "submission-source";
        record.sourceWorkRequestId = "work-request-source";
        record.title = "Requirement " + id;
        record.statement = "Statement " + id;
        record.acceptanceCriteriaJson = "[\"criterion\"]";
        record.linkedDecisionIdsJson = "[]";
        record.status = "APPROVED";
        record.approvalId = "approval-1";
        record.recordDigest = "digest-" + id;
        record.createdAtUtc = kTimestamp;
        record.updatedAtUtc = kTimestamp;
        return record;
    }

    mayasaba::DecisionStorageRecord MakeDecision(std::string const& projectId, std::string const& id)
    {
        mayasaba::DecisionStorageRecord record;
        record.decisionId = id;
        record.projectId = projectId;
        record.decisionPointId = "point-1";
        record.version = 2;
        record.approvedEpoch = 4;
        record.question = "Question " + id;
        record.resolution = "Resolution " + id;
        record.rationale = "Rationale " + id;
        record.disposition = "APPROVED";
        record.schemaVersion = "1.0.0";
        record.recordDigest = "digest-" + id;
        record.createdAtUtc = kTimestamp;
        return record;
    }

    ScopedContribution MakeContribution(std::string const& projectId, std::string const& submissionId)
    {
        ScopedContribution scoped;
        scoped.projectId = projectId;
        scoped.contribution.submissionId = submissionId;
        scoped.contribution.body = "SENSITIVE-BODY-TOKEN";
        scoped.contribution.createdAt = kTimestamp;
        scoped.contribution.isControlOnly = false;

        mayasaba::AttachmentRecord attachment;
        attachment.id = "attachment-" + submissionId;
        attachment.projectId = projectId;
        attachment.submissionId = submissionId;
        attachment.fileName = "notes.txt";
        attachment.fileSize = 12;
        attachment.sha256 = "0123456789abcdef";
        attachment.detectedType = "text/plain";
        attachment.storagePath = "C:/SENSITIVE-ATTACHMENT-STORAGE-TOKEN/blob";
        attachment.sourcePath = "C:/SENSITIVE-ATTACHMENT-SOURCE-TOKEN/notes.txt";
        attachment.status = "COMMITTED";
        attachment.errorMessage = "SENSITIVE-DIAGNOSTIC-TOKEN";
        attachment.version = 2;
        attachment.createdAt = kTimestamp;
        scoped.contribution.attachments.push_back(attachment);
        return scoped;
    }

    mayasaba::CouncilDecisionPointStorageRecord MakeCouncilPoint(std::string const& projectId, std::string const& id)
    {
        mayasaba::CouncilDecisionPointStorageRecord record;
        record.decisionPointId = id;
        record.projectId = projectId;
        record.projectPointOrdinal = 0;
        record.triggerKey = "trigger-1";
        record.triggerClass = 1;
        record.normalizedSubject = "Subject " + id;
        record.questionEn = "Should the change be accepted?";
        record.approvedEpoch = 4;
        record.contextDigest = "context-" + id;
        record.affectedAuthorityIdsJson = "[]";
        record.baselineContractDigest = "baseline";
        record.terminal = false;
        record.terminalOutcome = 0;
        record.currentRoundNumber = 1;
        record.roundIdsJson = "[]";
        record.createdAtUtc = kTimestamp;
        return record;
    }

    mayasaba::TaskRecord MakeTask(std::string const& projectId, std::string const& id)
    {
        mayasaba::TaskRecord record;
        record.taskId = id;
        record.projectId = projectId;
        record.approvedEpoch = 4;
        record.graphRevision = 2;
        record.taskContractDigest = "contract-" + id;
        record.state = "COMPLETED";
        record.assignedCli = "claude-code";
        record.recordVersion = 5;
        record.createdAtUtc = kTimestamp;
        record.updatedAtUtc = kTimestamp;
        record.workRequestId = "work-request-1";
        record.snapshotDigest = "snapshot-1";
        record.readScopeJson = "[\"C:/SENSITIVE-SCOPE-TOKEN\"]";
        record.writeScopeJson = "[\"C:/SENSITIVE-SCOPE-TOKEN\"]";
        record.forbiddenPathsJson = "[\"C:/SENSITIVE-SCOPE-TOKEN\"]";
        record.allowedCapabilitiesJson = "[\"read\"]";
        record.blockingCriteriaJson = "[]";
        record.writeCapable = true;
        record.maxActiveDurationMs = 1000;
        record.attemptSequence = 1;
        record.activeAttemptId = "attempt-1";
        record.activeLeaseId = "lease-1";
        record.minimumValidFencingVersion = 1;
        return record;
    }

    mayasaba::LeaseRecord MakeLease(std::string const& projectId, std::string const& id)
    {
        mayasaba::LeaseRecord record;
        record.leaseId = id;
        record.projectId = projectId;
        record.taskId = "task-1";
        record.attemptId = "attempt-1";
        record.cliKey = "claude-code";
        record.sessionId = "session-1";
        record.approvedEpoch = 4;
        record.fencingVersion = 2;
        record.state = "ACTIVE";
        record.createdAtUtc = kTimestamp;
        record.updatedAtUtc = kTimestamp;
        record.recordVersion = 1;
        return record;
    }

    mayasaba::ValidationVerdictStorageRecord MakeValidation(std::string const& projectId, std::string const& id)
    {
        mayasaba::ValidationVerdictStorageRecord record;
        record.matrixId = id;
        record.projectId = projectId;
        record.taskId = "task-1";
        record.attemptId = "attempt-1";
        record.workKind = "IMPLEMENTATION";
        record.state = "PASSED";
        record.allBlockingPassed = true;
        record.manifestDigest = "manifest-digest";
        record.payloadJson = "{\"raw\":\"SENSITIVE-VALIDATION-PAYLOAD-TOKEN\"}";
        record.createdAtUtc = kTimestamp;
        return record;
    }

    mayasaba::PublicationJournalStorageRecord MakePublication(std::string const& projectId, std::string const& id)
    {
        mayasaba::PublicationJournalStorageRecord record;
        record.publicationId = id;
        record.projectId = projectId;
        record.taskId = "task-1";
        record.attemptId = "attempt-1";
        record.fencingVersion = 2;
        record.state = "COMMITTED";
        record.journalDirectory = "C:/SENSITIVE-JOURNAL-TOKEN/journal";
        record.payloadJson = "{\"reasoning\":\"SENSITIVE-PAYLOAD-TOKEN\"}";
        record.createdAtUtc = kTimestamp;
        record.updatedAtUtc = kTimestamp;
        return record;
    }

    mayasaba::DeliverySummaryStorageRecord MakeDelivery(std::string const& projectId, std::string const& id)
    {
        mayasaba::DeliverySummaryStorageRecord record;
        record.summaryId = id;
        record.publicationId = "publication-1";
        record.projectId = projectId;
        record.taskId = "task-1";
        record.attemptId = "attempt-1";
        record.disposition = "DELIVERED";
        record.cardTitleEn = "Delivery";
        record.summaryEn = "The change was delivered.";
        record.payloadJson = "{\"raw\":\"SENSITIVE-DELIVERY-PAYLOAD-TOKEN\"}";
        record.createdAtUtc = kTimestamp;
        return record;
    }

    mayasaba::EvidenceManifestStorageRecord MakeEvidenceManifest(std::string const& projectId, std::string const& id)
    {
        mayasaba::EvidenceManifestStorageRecord record;
        record.manifestId = id;
        record.projectId = projectId;
        record.taskId = "task-1";
        record.attemptId = "attempt-1";
        record.fencingVersion = 2;
        record.manifestDigest = "manifest-digest";
        record.payloadJson = "{\"raw\":\"SENSITIVE-MANIFEST-PAYLOAD-TOKEN\"}";
        record.createdAtUtc = kTimestamp;
        return record;
    }

    mayasaba::WorkRequestStorageRecord MakeWorkRequest(std::string const& projectId, std::string const& id)
    {
        mayasaba::WorkRequestStorageRecord record;
        record.workRequestId = id;
        record.projectId = projectId;
        record.contributionId = "submission-source";
        record.operationId = "operation-1";
        record.idempotencyKey = "idempotency-1";
        record.approvedEpoch = 4;
        record.contextDigest = "context-1";
        record.normalizedScope = "SENSITIVE-FREEFORM-TOKEN";
        record.requirementIdsJson = "[]";
        record.decisionIdsJson = "[]";
        record.status = "AUTHORIZED";
        record.authorizationCommandId = "command-1";
        record.policyRuleId = "rule-1";
        record.recordDigest = "digest-1";
        record.createdAtUtc = kTimestamp;
        record.updatedAtUtc = kTimestamp;
        return record;
    }

    mayasaba::EngineeringRequestStorageRecord MakeEngineeringRequest(std::string const& projectId, std::string const& id)
    {
        mayasaba::EngineeringRequestStorageRecord record;
        record.requestId = id;
        record.projectId = projectId;
        record.idempotencyKey = "idempotency-1";
        record.currentStep = 1;
        record.payloadJson = "{\"raw\":\"SENSITIVE-ENGINEERING-PAYLOAD-TOKEN\"}";

        mayasaba::RequestContextSnapshotRow context;
        context.snapshotId = "snapshot-1";
        context.requestId = id;
        context.projectId = projectId;
        context.approvedEpoch = 4;
        context.requestText = "SENSITIVE-REQUEST-TEXT-TOKEN";
        context.contextDigest = "context-1";
        context.createdAtUtc = kTimestamp;
        record.requestContext = context;

        mayasaba::CliIntakeRow intake;
        intake.intakeId = "intake-1";
        intake.requestId = id;
        intake.projectId = projectId;
        intake.cliKey = "hermes";
        intake.payloadJson = "{\"raw\":\"SENSITIVE-INTAKE-PAYLOAD-TOKEN\"}";
        record.intakes.push_back(intake);
        return record;
    }

    EvidenceSource MakeSource()
    {
        EvidenceSource source;
        source.project.loaded = true;
        source.project.records.push_back(MakeProject(kProjectA, kDomainA));

        source.requirements.loaded = true;
        source.requirements.records.push_back(MakeRequirement(kProjectA, "req-a2"));
        source.requirements.records.push_back(MakeRequirement(kProjectA, "req-a1"));
        source.requirements.records.push_back(MakeRequirement(kProjectB, "req-b1"));

        source.decisions.loaded = true;
        source.decisions.records.push_back(MakeDecision(kProjectA, "decision-a"));

        source.contributions.loaded = true;
        source.contributions.records.push_back(MakeContribution(kProjectA, "sub-a"));
        source.contributions.records.push_back(MakeContribution(kProjectB, "sub-b"));

        source.councilDecisionPoints.loaded = true;
        source.councilDecisionPoints.records.push_back(MakeCouncilPoint(kProjectA, "point-a"));

        source.tasks.loaded = true;
        source.tasks.records.push_back(MakeTask(kProjectA, "task-a"));
        source.tasks.records.push_back(MakeTask(kProjectB, "task-b"));

        source.leases.loaded = true;
        source.leases.records.push_back(MakeLease(kProjectA, "lease-a"));

        source.validationVerdicts.loaded = true;
        source.validationVerdicts.records.push_back(MakeValidation(kProjectA, "matrix-a"));

        source.publicationJournal.loaded = true;
        source.publicationJournal.records.push_back(MakePublication(kProjectA, "publication-a"));

        source.deliverySummaries.loaded = true;
        source.deliverySummaries.records.push_back(MakeDelivery(kProjectA, "summary-a"));

        source.evidenceManifests.loaded = true;
        source.evidenceManifests.records.push_back(MakeEvidenceManifest(kProjectA, "manifest-a"));

        source.workRequests.loaded = true;
        source.workRequests.records.push_back(MakeWorkRequest(kProjectA, "work-request-a"));

        source.engineeringRequests.loaded = true;
        source.engineeringRequests.records.push_back(MakeEngineeringRequest(kProjectA, "request-a"));
        return source;
    }

    ExportRequest MakeRequest(std::vector<ExportSection> sections)
    {
        ExportRequest request;
        request.projectId = kProjectA;
        request.projectDomainId = kDomainA;
        request.sections = std::move(sections);
        request.requestedAtUtc = "2026-12-10T12:00:00.000Z";
        return request;
    }

    ExportSectionDocument const* FindSection(ExportBundle const& bundle, ExportSection section)
    {
        for (auto const& document : bundle.sections)
        {
            if (document.section == section)
            {
                return &document;
            }
        }
        return nullptr;
    }

    struct TempDirectory
    {
        fs::path path;

        TempDirectory()
        {
            static unsigned counter = 0;
            ++counter;
            auto const stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            path = fs::temp_directory_path() /
                ("mayasaba-evidence-export-tests-" + std::to_string(stamp) + "-" + std::to_string(counter));
            std::error_code error;
            fs::create_directories(path, error);
            if (error)
            {
                throw std::runtime_error("Could not create the test directory: " + error.message());
            }
        }

        ~TempDirectory()
        {
            std::error_code error;
            fs::remove_all(path, error);
        }
    };
}

int main()
{
    int passed = 0;
    try
    {
        std::cout << "Evidence export tests\n";

        // 1. Determinism: same input -> byte-identical output; record order and
        //    request order do not change the bytes; PROJECT is always first;
        //    section digests bind the exact document bytes; complete evidence
        //    is the only case that certifies.
        {
            EvidenceSource source = MakeSource();
            ExportRequest request = MakeRequest({ ExportSection::Requirements, ExportSection::Contributions });
            ExportResult const first = AssembleExport(request, source);
            REQUIRE(first.ok);
            REQUIRE(first.bundle.certified);
            REQUIRE(first.bundle.certificationReasonEn == "Every requested section is complete.");
            REQUIRE(!first.bundle.sections.empty());
            REQUIRE(first.bundle.sections.front().section == ExportSection::Project);

            auto const bundleDigest = mayasaba::Sha256Hex(first.bundle.bundleJson);
            REQUIRE(bundleDigest.has_value());
            REQUIRE(*bundleDigest == first.bundle.bundleSha256);

            for (auto const& document : first.bundle.sections)
            {
                auto const sectionDigest = mayasaba::Sha256Hex(document.documentJson);
                REQUIRE(sectionDigest.has_value());
                REQUIRE(*sectionDigest == document.documentSha256);
            }

            ExportResult const second = AssembleExport(request, source);
            REQUIRE(second.ok);
            REQUIRE(second.bundle.bundleJson == first.bundle.bundleJson);
            REQUIRE(second.bundle.bundleSha256 == first.bundle.bundleSha256);

            std::reverse(source.requirements.records.begin(), source.requirements.records.end());
            std::reverse(source.contributions.records.begin(), source.contributions.records.end());
            ExportResult const third = AssembleExport(request, source);
            REQUIRE(third.ok);
            REQUIRE(third.bundle.bundleJson == first.bundle.bundleJson);

            ExportRequest reordered = MakeRequest({ ExportSection::Contributions, ExportSection::Requirements });
            ExportResult const fourth = AssembleExport(reordered, source);
            REQUIRE(fourth.ok);
            REQUIRE(fourth.bundle.bundleJson == first.bundle.bundleJson);

            ExportRequest bare = MakeRequest({});
            ExportResult const bareResult = AssembleExport(bare, source);
            REQUIRE(bareResult.ok);
            REQUIRE(bareResult.bundle.sections.size() == 1u);
            REQUIRE(bareResult.bundle.sections.front().section == ExportSection::Project);
            ++passed;
        }

        // 2. Redaction of each sensitive class: the value never appears, the
        //    English marker naming the reason does, and the manifest declares
        //    the policy for every class.
        {
            EvidenceSource source = MakeSource();
            ExportRequest request = MakeRequest(AllExportSections());
            ExportResult const result = AssembleExport(request, source);
            REQUIRE(result.ok);

            std::string const& bundle = result.bundle.bundleJson;
            for (char const* token : {
                "SENSITIVE-PATH-TOKEN",
                "SENSITIVE-DRAFT-TOKEN",
                "SENSITIVE-FILEID-TOKEN",
                "SENSITIVE-JOURNAL-TOKEN",
                "SENSITIVE-PAYLOAD-TOKEN",
                "SENSITIVE-FREEFORM-TOKEN",
                "SENSITIVE-ATTACHMENT-STORAGE-TOKEN",
                "SENSITIVE-ATTACHMENT-SOURCE-TOKEN",
                "SENSITIVE-DIAGNOSTIC-TOKEN",
                "SENSITIVE-BODY-TOKEN",
                "SENSITIVE-SCOPE-TOKEN",
                "SENSITIVE-VALIDATION-PAYLOAD-TOKEN",
                "SENSITIVE-DELIVERY-PAYLOAD-TOKEN",
                "SENSITIVE-MANIFEST-PAYLOAD-TOKEN",
                "SENSITIVE-ENGINEERING-PAYLOAD-TOKEN",
                "SENSITIVE-REQUEST-TEXT-TOKEN",
                "SENSITIVE-INTAKE-PAYLOAD-TOKEN" })
            {
                REQUIRE(!Contains(bundle, token));
            }

            for (RedactionReason reason : AllRedactionReasons())
            {
                REQUIRE(Contains(bundle, RedactionMarker(reason)));
                REQUIRE(Contains(result.bundle.manifestJson, std::string(RedactionReasonCode(reason))));
            }

            // A redacted record keeps its identity: the export is still useful
            // for integrity even where prose is withheld.
            REQUIRE(Contains(bundle, "sub-a"));
            REQUIRE(Contains(bundle, "publication-a"));

            auto const* contributions = FindSection(result.bundle, ExportSection::Contributions);
            REQUIRE(contributions != nullptr);
            REQUIRE(contributions->redactedFields > 0);
            REQUIRE(Contains(result.bundle.manifestJson, "\"redactedFieldCount\""));
            ++passed;
        }

        // 3. Project isolation: another project's records never appear, and the
        //    exclusion is counted rather than silent.
        {
            EvidenceSource source = MakeSource();
            ExportRequest request = MakeRequest(AllExportSections());
            ExportResult const result = AssembleExport(request, source);
            REQUIRE(result.ok);

            std::string const& bundle = result.bundle.bundleJson;
            REQUIRE(!Contains(bundle, "req-b1"));
            REQUIRE(!Contains(bundle, "sub-b"));
            REQUIRE(!Contains(bundle, "task-b"));
            REQUIRE(!Contains(bundle, kProjectB));

            auto const* requirements = FindSection(result.bundle, ExportSection::Requirements);
            REQUIRE(requirements != nullptr);
            REQUIRE(requirements->recordCount == 2u);
            REQUIRE(requirements->foreignRecordsExcluded == 1u);

            auto const* contributions = FindSection(result.bundle, ExportSection::Contributions);
            REQUIRE(contributions != nullptr);
            REQUIRE(contributions->recordCount == 1u);
            REQUIRE(contributions->foreignRecordsExcluded == 1u);
            ++passed;
        }

        // 4. A missing section is explicit: it appears with MISSING and a
        //    reason, and it blocks certification.
        {
            EvidenceSource source = MakeSource();
            source.tasks = {};
            source.tasks.reasonEn = "The task section was not loaded for this export.";

            ExportRequest request = MakeRequest({ ExportSection::Tasks });
            ExportResult const result = AssembleExport(request, source);
            REQUIRE(result.ok);
            REQUIRE(!result.bundle.certified);

            auto const* tasks = FindSection(result.bundle, ExportSection::Tasks);
            REQUIRE(tasks != nullptr);
            REQUIRE(tasks->completeness == SectionCompleteness::Missing);
            REQUIRE(tasks->recordCount == 0u);
            REQUIRE(Contains(tasks->documentJson, "The task section was not loaded for this export."));
            REQUIRE(Contains(result.bundle.certificationReasonEn, "TASKS"));
            REQUIRE(Contains(result.bundle.certificationReasonEn, "MISSING"));
            ++passed;
        }

        // 5. Incomplete evidence is not certified even when records exist.
        {
            EvidenceSource source = MakeSource();
            source.validationVerdicts.loaded = true;
            source.validationVerdicts.complete = false;
            source.validationVerdicts.reasonEn = "Only the first page of verdicts was loaded.";

            ExportRequest request = MakeRequest({ ExportSection::ValidationVerdicts });
            ExportResult const result = AssembleExport(request, source);
            REQUIRE(result.ok);
            REQUIRE(!result.bundle.certified);

            auto const* section = FindSection(result.bundle, ExportSection::ValidationVerdicts);
            REQUIRE(section != nullptr);
            REQUIRE(section->completeness == SectionCompleteness::Partial);
            REQUIRE(section->recordCount == 1u);
            REQUIRE(Contains(result.bundle.certificationReasonEn, "PARTIAL"));
            ++passed;
        }

        // 6. A source that supplies records without declaring the section
        //    loaded is refused, not reinterpreted.
        {
            EvidenceSource source = MakeSource();
            source.leases.loaded = false;
            source.leases.records.push_back(MakeLease(kProjectA, "lease-a"));

            ExportRequest request = MakeRequest({ ExportSection::Leases });
            ExportResult const result = AssembleExport(request, source);
            REQUIRE(!result.ok);
            REQUIRE(result.errorCode == export_error::InvalidSourceSection);
            REQUIRE(result.bundle.bundleJson.empty());
            ++passed;
        }

        // 7. Project identity is checked before anything is exported.
        {
            EvidenceSource source = MakeSource();
            ExportRequest request = MakeRequest(AllExportSections());

            request.projectId = kProjectB;
            ExportResult const wrongId = AssembleExport(request, source);
            REQUIRE(!wrongId.ok);
            REQUIRE(wrongId.errorCode == export_error::ProjectNotFound);

            request.projectId = kProjectA;
            request.projectDomainId = "99999999-9999-4999-8999-999999999999";
            ExportResult const wrongDomain = AssembleExport(request, source);
            REQUIRE(!wrongDomain.ok);
            REQUIRE(wrongDomain.errorCode == export_error::ProjectIdentityMismatch);
            ++passed;
        }

        // 8. An oversized bundle is refused, never truncated.
        {
            EvidenceSource source = MakeSource();
            ExportRequest request = MakeRequest(AllExportSections());
            request.maxBundleBytes = 64;
            request.maxSectionBytes = 64;
            ExportResult const result = AssembleExport(request, source);
            REQUIRE(!result.ok);
            REQUIRE(result.errorCode == export_error::SizeLimitExceeded);
            REQUIRE(result.bundle.bundleJson.empty());
            ++passed;
        }

        // 9. Bounded atomic write: success publishes the exact bytes; the
        //    destination policy refuses an unobserved file, a changed file, and
        //    replaces only an exactly observed one.
        {
            TempDirectory temp;
            EvidenceSource source = MakeSource();
            ExportRequest request = MakeRequest({ ExportSection::Requirements });
            request.destination = ExportDestination::WriteFile;
            request.destinationPath = temp.path / "evidence-bundle.json";

            ExportResult const assembled = AssembleExport(request, source);
            REQUIRE(assembled.ok);

            WriteOutcome const first = WriteExportBundle(assembled.bundle, request);
            REQUIRE(first.ok);
            REQUIRE(fs::exists(request.destinationPath));
            REQUIRE(first.writtenSha256 == assembled.bundle.bundleSha256);
            {
                std::ifstream input(request.destinationPath, std::ios::binary);
                std::string const content((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
                REQUIRE(content == assembled.bundle.bundleJson);
            }

            WriteOutcome const second = WriteExportBundle(assembled.bundle, request);
            REQUIRE(!second.ok);
            REQUIRE(second.errorCode == export_error::DestinationExists);

            DestinationExpectation wrong;
            wrong.mode = DestinationExpectation::Mode::ReplaceObserved;
            wrong.observedSha256 = std::string(64, '0');
            wrong.observedSize = 0;
            WriteOutcome const changed = WriteExportBundle(assembled.bundle, request, wrong);
            REQUIRE(!changed.ok);
            REQUIRE(changed.errorCode == export_error::DestinationChanged);

            DestinationExpectation observed;
            observed.mode = DestinationExpectation::Mode::ReplaceObserved;
            observed.observedSha256 = first.writtenSha256;
            observed.observedSize = first.writtenBytes;
            WriteOutcome const replaced = WriteExportBundle(assembled.bundle, request, observed);
            REQUIRE(replaced.ok);
            ++passed;
        }

        // 10. An interrupted write leaves no destination and no staging file,
        //     and a later attempt succeeds.
        {
            TempDirectory temp;
            EvidenceSource source = MakeSource();
            ExportRequest request = MakeRequest({ ExportSection::Requirements });
            request.destination = ExportDestination::WriteFile;
            request.destinationPath = temp.path / "interrupted.json";

            ExportResult const assembled = AssembleExport(request, source);
            REQUIRE(assembled.ok);

            WriteHooks hooks;
            hooks.beforeRename = []() { throw std::runtime_error("injected interruption"); };
            WriteOutcome const interrupted = WriteExportBundle(assembled.bundle, request, {}, hooks);
            REQUIRE(!interrupted.ok);
            REQUIRE(interrupted.errorCode == export_error::WriteInterrupted);
            REQUIRE(!fs::exists(request.destinationPath));
            fs::path staged = request.destinationPath;
            staged += ".mayasaba-partial";
            REQUIRE(!fs::exists(staged));

            WriteOutcome const retried = WriteExportBundle(assembled.bundle, request);
            REQUIRE(retried.ok);
            REQUIRE(fs::exists(request.destinationPath));
            ++passed;
        }

        // 11. A write without an explicit destination decision is refused.
        {
            EvidenceSource source = MakeSource();
            ExportRequest request = MakeRequest({ ExportSection::Requirements });
            ExportResult const assembled = AssembleExport(request, source);
            REQUIRE(assembled.ok);

            WriteOutcome const outcome = WriteExportBundle(assembled.bundle, request);
            REQUIRE(!outcome.ok);
            REQUIRE(outcome.errorCode == export_error::DestinationNotDecided);
            ++passed;
        }

        // 12. The writer recomputes the bundle digest and refuses tampered bytes.
        {
            TempDirectory temp;
            EvidenceSource source = MakeSource();
            ExportRequest request = MakeRequest({ ExportSection::Requirements });
            request.destination = ExportDestination::WriteFile;
            request.destinationPath = temp.path / "tampered.json";

            ExportResult assembled = AssembleExport(request, source);
            REQUIRE(assembled.ok);
            assembled.bundle.bundleJson.push_back(' ');

            WriteOutcome const outcome = WriteExportBundle(assembled.bundle, request);
            REQUIRE(!outcome.ok);
            REQUIRE(outcome.errorCode == export_error::BundleDigestMismatch);
            REQUIRE(!fs::exists(request.destinationPath));
            ++passed;
        }

        std::cout << "PASS: " << passed << " evidence export groups\n";
        return 0;
    }
    catch (std::exception const& exception)
    {
        std::cerr << "FAIL after " << passed << " groups: " << exception.what() << '\n';
        return 1;
    }
}
