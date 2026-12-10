#pragma once
// UXE-12 Project Evidence Export - pure bundle assembler and bounded writer.
//
// This module owns no record and no state machine. It reads owner records that
// the owning services already loaded (Storage.h) and produces a deterministic,
// project-scoped export bundle with an explicit manifest. It never queries the
// store, never launches a process and never decides authorization: the caller
// supplies an explicitly authorized destination decision.
//
// Invariants:
//   - Project isolation is enforced per record, not per section: a record whose
//     owning project id differs from the request's is excluded and counted, and
//     it never appears in the bundle bytes.
//   - Redaction is default-deny and field-classified. Every field of every
//     record is written by name with an explicit policy; nothing is copied
//     wholesale. Redaction is never a substring search over prose, and it
//     replaces a value with an English marker that names the reason.
//   - A section that was not loaded is MISSING, never "empty and complete".
//     Incomplete evidence is never described as certified.
//   - Output is canonical `mayasaba-jcs-1` bytes (CanonicalJson.h), so the same
//     input always produces byte-identical output regardless of record order.
//   - Digests come from Sha256Hex and are computed here, never trusted from the
//     caller. A digest that cannot be computed fails the operation closed.
//   - The writer stages to a temporary sibling, flushes, verifies the staged
//     bytes, then renames. It refuses to replace a destination the caller has
//     not observed byte-for-byte, and it never leaves a half-written file.
//
// The bundle is a record, not a certificate: `certified` is true only when
// every requested section is COMPLETE. Redaction is declared policy, not
// incompleteness, and the manifest states every withheld field class.

#include "Storage.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mayasaba::evidence::exporting
{
    inline constexpr char const* kBundleSchema = "mayasaba.project-evidence-export";
    inline constexpr char const* kManifestSchema = "mayasaba.project-evidence-export.manifest";
    inline constexpr char const* kFormatVersion = "1.0.0";

    // Fixed enumeration order. The bundle always contains PROJECT first, then
    // every requested section in this order, so request order never changes
    // the bytes.
    enum class ExportSection
    {
        Project = 0,
        Requirements,
        Decisions,
        Contributions,
        CouncilDecisionPoints,
        Tasks,
        Leases,
        ValidationVerdicts,
        PublicationJournal,
        DeliverySummaries,
        EvidenceManifests,
        WorkRequests,
        EngineeringRequests,
    };

    std::string_view ExportSectionName(ExportSection section) noexcept;
    std::optional<ExportSection> ExportSectionFromName(std::string_view name) noexcept;
    std::vector<ExportSection> AllExportSections();

    enum class SectionCompleteness
    {
        Complete = 0,
        Partial,
        Missing,
    };

    std::string_view CompletenessName(SectionCompleteness completeness) noexcept;

    // Field-level redaction classes. Each class has exactly one English marker
    // and one English explanation, both registered in the manifest's policy
    // table so a reader can interpret every marker without the source.
    enum class RedactionReason
    {
        LocalFilesystemPath = 0,
        UnsavedDraftText,
        HostFileIdentity,
        UnclassifiedPayload,
        FreeFormText,
        DiagnosticText,
    };

    std::string_view RedactionReasonCode(RedactionReason reason) noexcept;
    std::string_view RedactionReasonText(RedactionReason reason) noexcept;
    std::string RedactionMarker(RedactionReason reason);
    std::vector<RedactionReason> AllRedactionReasons();

    // One owner-owned section of already-loaded records. Default-deny: a
    // section is missing unless the caller states that it loaded it.
    template <typename Record>
    struct SourceSection
    {
        // False when the caller did not load this section at all.
        bool loaded{false};
        // False when only part of the section was loaded (paging, filtering or
        // an interrupted query). `reasonEn` must then say what is missing.
        bool complete{true};
        std::string reasonEn;
        std::vector<Record> records;
    };

    // Contribution carries no project identity of its own (Storage.h), so the
    // caller states the project the loaded rows belong to. An unscoped or
    // foreign row is excluded rather than guessed at.
    struct ScopedContribution
    {
        std::string projectId;
        Contribution contribution;
    };

    // Every owner record type the export reads. Each section is independent:
    // leaving one unloaded marks only that section MISSING.
    struct EvidenceSource
    {
        SourceSection<ProjectRecord> project;
        SourceSection<RequirementStorageRecord> requirements;
        SourceSection<DecisionStorageRecord> decisions;
        SourceSection<ScopedContribution> contributions;
        SourceSection<CouncilDecisionPointStorageRecord> councilDecisionPoints;
        SourceSection<TaskRecord> tasks;
        SourceSection<LeaseRecord> leases;
        SourceSection<ValidationVerdictStorageRecord> validationVerdicts;
        SourceSection<PublicationJournalStorageRecord> publicationJournal;
        SourceSection<DeliverySummaryStorageRecord> deliverySummaries;
        SourceSection<EvidenceManifestStorageRecord> evidenceManifests;
        SourceSection<WorkRequestStorageRecord> workRequests;
        SourceSection<EngineeringRequestStorageRecord> engineeringRequests;
    };

    enum class ExportDestination
    {
        // The caller asked for the assembled bundle only.
        ReturnOnly = 0,
        // The caller explicitly authorized writing to `destinationPath`.
        WriteFile,
    };

    struct ExportRequest
    {
        // Required. Must match the supplied ProjectRecord id.
        std::string projectId;
        // Optional extra identity check against ProjectRecord.domainId.
        std::string projectDomainId;
        // Requested sections. PROJECT is always exported; duplicates and order
        // are normalized. An empty list exports PROJECT alone.
        std::vector<ExportSection> sections;
        ExportDestination destination{ExportDestination::ReturnOnly};
        std::filesystem::path destinationPath;
        // Optional. When non-empty it must be a canonical UTC timestamp.
        std::string requestedAtUtc;
        // Bounds. All must be non-zero. A document that exceeds its bound is
        // refused, never truncated.
        std::size_t maxBundleBytes{16u << 20};
        std::size_t maxSectionBytes{8u << 20};
        std::size_t maxFileBytes{16u << 20};
    };

    struct SourceRecordIdentity
    {
        std::string id;
        // The owner record's own version field as text, or empty when the
        // record type declares none. The section document digest still binds
        // the exact content.
        std::string version;
    };

    struct ExportSectionDocument
    {
        ExportSection section{ExportSection::Project};
        SectionCompleteness completeness{SectionCompleteness::Missing};
        std::string reasonEn;
        std::size_t recordCount{0};
        std::size_t foreignRecordsExcluded{0};
        std::size_t redactedFields{0};
        std::vector<std::string> omissionsEn;
        std::vector<SourceRecordIdentity> recordIdentities;
        std::string documentJson;
        std::string documentSha256;
    };

    struct ExportBundle
    {
        std::string manifestJson;
        std::vector<ExportSectionDocument> sections;
        std::string bundleJson;
        std::string bundleSha256;
        bool certified{false};
        std::string certificationReasonEn;
    };

    struct ExportResult
    {
        bool ok{false};
        std::string errorCode;
        std::string errorEn;
        ExportBundle bundle;
    };

    // Assembles the bundle. Deterministic and total: for a valid request it
    // produces exactly one bundle, and for an invalid one it refuses with an
    // exact code and English reason. It performs no IO.
    ExportResult AssembleExport(ExportRequest const& request, EvidenceSource const& source);

    // What the caller observed at the destination before asking for a write.
    struct DestinationExpectation
    {
        enum class Mode
        {
            // The destination must be absent.
            MustNotExist = 0,
            // The caller inspected an existing file and recorded its exact
            // bytes. The write replaces it only while it is still identical.
            ReplaceObserved,
        };

        Mode mode{Mode::MustNotExist};
        // Required for ReplaceObserved: the file's SHA-256 hex and byte size.
        std::string observedSha256;
        std::uint64_t observedSize{0};
    };

    struct WriteHooks
    {
        // Test-only injection point, called after the staged file is written
        // and verified but before the rename. Throwing simulates an
        // interruption; the staged file is removed and the destination is left
        // untouched.
        std::function<void()> beforeRename;
    };

    struct WriteOutcome
    {
        bool ok{false};
        std::string errorCode;
        std::string errorEn;
        // Non-error qualification, e.g. a rename that reported an error but
        // whose destination was verified to hold the exact bundle.
        std::string noteEn;
        std::string writtenSha256;
        std::uint64_t writtenBytes{0};
        std::filesystem::path destinationPath;
    };

    // Writes `bundle` to `request.destinationPath` atomically.
    //
    // Ordering: recompute the bundle digest (never trust the supplied one) ->
    // check the destination against the expectation -> write a temporary
    // sibling -> flush and close -> re-hash the staged bytes -> optional hook ->
    // re-check the destination -> rename -> verify the destination.
    //
    // A refusal before the rename removes the staged file and changes nothing.
    // A rename whose outcome cannot be established reports UNKNOWN and leaves
    // both paths in place for inspection rather than guessing.
    //
    // The staging path is the destination plus `.mayasaba-partial`. An existing
    // file there is never overwritten: a leftover from an earlier crash is
    // reported so the user can inspect it.
    //
    // Residual limit: the destination is re-verified immediately before the
    // rename, but a portable rename cannot exclude a concurrent writer that
    // replaces the destination in the final interval. A caller that needs a
    // hard compare-and-swap must supply an OS-level mechanism.
    WriteOutcome WriteExportBundle(ExportBundle const& bundle,
        ExportRequest const& request,
        DestinationExpectation const& expectation = {},
        WriteHooks const& hooks = {});

    // Registered refusal codes. They are stable strings: tests and receipts
    // compare them by name.
    namespace export_error
    {
        inline constexpr char const* ProjectNotFound = "PROJECT_NOT_FOUND";
        inline constexpr char const* ProjectIdentityMismatch = "PROJECT_IDENTITY_MISMATCH";
        inline constexpr char const* InvalidSourceSection = "INVALID_SOURCE_SECTION";
        inline constexpr char const* InvalidRequest = "INVALID_REQUEST";
        inline constexpr char const* SizeLimitExceeded = "SIZE_LIMIT_EXCEEDED";
        inline constexpr char const* CanonicalizationFailed = "CANONICALIZATION_FAILED";
        inline constexpr char const* DigestUnavailable = "DIGEST_UNAVAILABLE";
        inline constexpr char const* DestinationNotDecided = "DESTINATION_NOT_DECIDED";
        inline constexpr char const* DestinationPathRequired = "DESTINATION_PATH_REQUIRED";
        inline constexpr char const* BundleNotAssembled = "BUNDLE_NOT_ASSEMBLED";
        inline constexpr char const* BundleDigestMismatch = "BUNDLE_DIGEST_MISMATCH";
        inline constexpr char const* DestinationUnavailable = "DESTINATION_UNAVAILABLE";
        inline constexpr char const* DestinationExists = "DESTINATION_EXISTS";
        inline constexpr char const* DestinationMissing = "DESTINATION_MISSING";
        inline constexpr char const* DestinationChanged = "DESTINATION_CHANGED";
        inline constexpr char const* StagingFileExists = "STAGING_FILE_EXISTS";
        inline constexpr char const* StagingOpenFailed = "STAGING_OPEN_FAILED";
        inline constexpr char const* StagingWriteFailed = "STAGING_WRITE_FAILED";
        inline constexpr char const* StagingVerifyFailed = "STAGING_VERIFY_FAILED";
        inline constexpr char const* WriteInterrupted = "WRITE_INTERRUPTED";
        inline constexpr char const* RenameFailed = "RENAME_FAILED";
        inline constexpr char const* UnknownPhysicalOutcome = "UNKNOWN_PHYSICAL_OUTCOME";
        inline constexpr char const* PostWriteVerificationFailed = "POST_WRITE_VERIFICATION_FAILED";
    }
}
