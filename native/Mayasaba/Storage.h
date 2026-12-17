#pragma once
#include "DeliveryContract.h"
#include "RetentionPolicy.h"
#include <filesystem>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <windows.h>
// The Windows SDK is expected to provide winsqlite3.h. Some SDK installs ship
// winsqlite3.lib without the header; in that case compile against the pinned
// declaration shim instead of failing the build. The system header is always
// preferred when present.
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

namespace mayasaba
{
    enum class ProjectLifecyclePhase
    {
        UNBOUND = 0,
        BINDING,
        OPEN_IDLE,
        OPEN_ACTIVE,
        PAUSED,
        CLOSING,
        CLOSED,
        REOPENING,
        BLOCKED
    };

    char const* ProjectLifecyclePhaseName(ProjectLifecyclePhase phase) noexcept;
    ProjectLifecyclePhase ParseProjectLifecyclePhase(std::string const& text);

    struct ProjectRecord
    {
        std::string id;
        std::string displayName;
        std::string canonicalPath;
        std::string draft;
        bool closed{};
        int version{};
        std::string lastOpenedAt;
        std::string filesystemIdentity;
        std::string domainId; // canonical UUID; legacy storage keys remain immutable
        std::uint64_t approvedEpoch{0};
        std::string closureStatus{"OPEN"}; // OPEN | CLOSING | CLOSED | REOPENING
        std::uint64_t admissionFenceGeneration{0};
        ProjectLifecyclePhase lifecyclePhase{ProjectLifecyclePhase::UNBOUND};
    };
    struct DirectoryOperationRecord
    {
        std::string operationId;
        std::string parentPath;
        std::string folderName;
        std::string targetPath;
        std::string state; // "INTENDED", "CREATED", "BOUND", "FAILED"
        std::string observedIdentity;
        std::string errorMessage;
        std::string createdAt;
        std::string updatedAt;
    };
    struct AttachmentRecord
    {
        std::string id;
        std::string projectId;
        std::string submissionId;
        std::string fileName;
        uint64_t fileSize{0};
        std::string sha256;
        std::string detectedType;
        std::string storagePath;
        std::string sourcePath;
        std::string status; // "SELECTED", "PREPARING", "READY", "REJECTED", "COMMITTED"
        std::string errorMessage;
        uint64_t version{1};
        std::string createdAt;
    };
    struct Contribution
    {
        std::string submissionId;
        std::string body;
        std::string createdAt;
        std::vector<AttachmentRecord> attachments{};
        bool isControlOnly{false};
    };
    enum class SaveDisposition { Saved, Duplicate, Conflict, RejectedClosed, Unknown };

    // Safe, structured diagnostic for a SaveContribution attempt. It never carries SQL,
    // file bytes or credentials: reasonEn is a short English explanation that may be shown
    // to the user and logged, and the two flags say whether the transaction was proven
    // rolled back and whether the connection can still be used.
    struct SaveContributionDetail
    {
        std::string reasonEn;
        // True when no transaction was open, or when a rollback was issued and SQLite
        // reported success. False means the physical transaction state is UNKNOWN.
        bool rollbackConfirmed{true};
        // False when the connection could not be returned to a usable state. Callers must
        // not keep using the store for writes; the record needs reconciliation.
        bool connectionUsable{true};
    };
    struct PendingSubmission { std::string id; std::string body; std::string attachmentManifest{}; };

    // Fail-closed English prose admission check for agent-authored outputs (C06 D6 / U2).
    // Rejects non-Latin scripts, BOM/non-ASCII non-typography bytes, and non-English tokens
    // while allowing exact registered technical identities (`allowedTechnicalTokens`).
    bool IsEnglishAgentProse(std::string_view text, std::vector<std::string> const& allowedTechnicalTokens = {});

    struct CliPinRecord
    {
        std::string cliKey;        // "hermes" | "kilo-code" | "claude-code"
        std::string canonicalPath;
        std::string stableIdentity;
        std::string sha256;
        std::string updatedAt;
    };

    struct AgentSessionRecord
    {
        std::string sessionId;
        std::string projectId;
        std::string cliKey;
        std::string state;         // ABSENT | STARTING | IDLE | BUSY | PAUSING | PAUSED | STOPPING | STOPPED | FAILED | UNKNOWN | RETIRED
        std::uint64_t approvedEpoch{0};
        std::string pinnedPath;
        std::string pinnedSha256;
        std::string cliSessionRef; // CLI's own session ID when observed
        std::string workspaceRoot;
        bool stopHold{false};
        std::string lastError;
        std::string startedAt;
        std::string updatedAt;
    };

    struct ChatTurnRecord
    {
        std::string turnId;
        std::string projectId;
        std::string contributionId;
        std::string submissionId;
        std::uint64_t turnOrdinal{0};
        std::string writerCli;     // WriterCliForOrdinal(turnOrdinal)
        std::uint64_t approvedEpoch{0};
        std::string contextDigest;
        std::string state;         // WAITING | COLLECTING_RESPONSES | DRAFTING | REVIEWING | REVISING | COMPLETED | BLOCKED | STOPPED
        std::string failureReason;
        int revisionCount{0};
        std::string createdAt;
        std::string updatedAt;
        bool isControlOnly{false};
    };

    struct AgentChatResponseRecord
    {
        std::string responseId;
        std::string turnId;
        std::string projectId;
        std::string cliKey;
        std::string sessionId;
        std::string contextDigest;
        std::string body;
        std::string bodyDigest;
        std::string status;        // ACCEPTED | FAILED | LANGUAGE_BLOCKED
        std::string errorMessage;
        std::string createdAt;
    };

    struct ChatReplyDraftRecord
    {
        std::string draftId;
        std::string turnId;
        std::string projectId;
        int revisionNum{0};        // 0 = initial draft, 1 = revised draft
        std::string writerCli;
        std::string body;
        std::string bodyDigest;
        std::string responseIdsJson;
        std::string createdAt;
    };

    struct ChatReplyReviewRecord
    {
        std::string reviewId;
        std::string turnId;
        std::string draftId;
        std::string draftDigest;
        std::string projectId;
        std::string reviewerCli;
        std::string disposition;   // APPROVED | BLOCKED
        std::string concerns;
        std::string blockingReason;
        std::string createdAt;
    };

    struct ConsolidatedChatReplyRecord
    {
        std::string replyId;
        std::string turnId;
        std::string projectId;
        std::string contributionId;
        std::uint64_t turnOrdinal{0};
        std::string writerCli;
        std::string finalDraftId;
        std::string finalDraftDigest;
        std::string reviewIdsJson;
        std::string responseIdsJson;
        std::string body;
        std::string attribution;
        std::string detailsText;
        std::string contextDigest;
        std::string createdAt;
    };

    // ------------------------------------------------------------------
    // Schema v6: MCF-v2 Durable Envelope Tracking, Context Synchronizer,
    // Tasks/Leases, Quiescent Project Closure & Backup Verification
    // ------------------------------------------------------------------

    struct McfOutboxRecord
    {
        delivery::OutboxEnvelope envelope;
        std::string sessionId;
        std::string contributionId;
        std::string contextDigest;
        int retryCount{0};
        std::string ackState{"QUEUED"}; // QUEUED | SENDING | RECEIVED | ACKNOWLEDGED | RETRY_WAIT | DEAD_LETTERED | EXPIRED_DISPOSABLE | BLOCKED
        bool superseded{false};
        std::string nextRetryAtUtc;
        std::string lastError;
        std::string updatedAtUtc;
    };

    struct McfInboxReceiptRecord
    {
        std::string receiptId;
        std::string envelopeId;
        std::string projectId;
        std::string approvedEpoch;
        std::string sessionId;
        std::string contributionId;
        std::string contextDigest;
        std::string orderingScope;
        std::uint64_t sequence{0};
        std::string payloadDigest;
        std::string ackState{"RECEIVED"}; // RECEIVED | ACKNOWLEDGED | APPLIED
        std::string receivedAtUtc;
        std::string acknowledgedAtUtc;
    };

    struct McfOutboxAttemptRecord
    {
        std::string attemptId;
        std::string envelopeId;
        int attemptNumber{0};
        std::string outcome; // SENDING | ACKNOWLEDGED | TIMEOUT | FAILED | DEAD_LETTERED | EXPIRED_DISPOSABLE
        std::string errorMessage;
        std::string attemptedAtUtc;
    };

    struct McfDeadLetterRecord
    {
        std::string deadLetterId;
        std::string envelopeId;
        std::string projectId;
        std::string approvedEpoch;
        std::string messageClass;
        std::string operationId;
        std::string effectId;
        std::string sessionId;
        std::string contributionId;
        std::string contextDigest;
        int retryCount{0};
        std::string reason;
        std::string replayedEnvelopeId;
        bool superseded{false};
        std::string deadLetteredAtUtc;
        // The explicit action that authorized the replay, recorded in the same
        // transaction that created its successor. Empty until a replay happens;
        // it is what makes the authorization auditable after a restart rather
        // than only visible in the caller's in-memory request.
        std::string replayAuthorizationRef;
    };

    struct McfInboundExpectation
    {
        std::string projectId;
        std::string approvedEpoch;
        std::string sessionId;
        std::string contributionId;
        std::string contextDigest;
        bool requireSessionMatch{false};
        bool requireContributionMatch{false};
        bool requireContextMatch{false};
    };

    struct McfInboundResult
    {
        bool admitted{false};
        bool duplicate{false};
        bool conflict{false};
        bool heldForGap{false};
        std::string rejectionCode;
        std::string reasonEn;
        std::optional<McfInboxReceiptRecord> receipt;
    };

    // The bounded reconciliation of one outbox row left in SENDING by a crash.
    // The physical outcome of the interrupted transport invocation is not
    // stored anywhere, so this never guesses one: it completes the row only
    // when the durable reply evidence exists, and otherwise preserves the
    // unknown outcome as a BLOCKED operational disposition (UNKNOWN is an
    // evidence status, BLOCKED the disposition; no new state machine).
    enum class McfSendingReconciliation
    {
        NotFound = 0,   // no outbox row with that identity
        NotSending,     // the row is not in SENDING; nothing was changed
        ReplyAdmitted,  // the reply receipt was found; the row is now ACKNOWLEDGED
        Unresolved,     // no reply evidence; the row is BLOCKED pending reconciliation
    };

    struct McfSendingReconcileResult
    {
        McfSendingReconciliation outcome{ McfSendingReconciliation::NotFound };
        std::string ackState; // the row's acknowledgement state after the call
        std::string reasonEn;
    };

    struct ContextSnapshotRecord
    {
        std::string snapshotId;
        std::string projectId;
        std::uint64_t approvedEpoch{0};
        std::uint64_t contextVersion{0};
        std::uint64_t graphRevision{0};
        std::string purpose{"TURN"};
        // COMPLETE | PARTIAL | UNKNOWN. There is deliberately no COMPLETE
        // default: an unset value has supplied no evidence, and the Context
        // Synchronizer derives the stored label from the validated source
        // manifest at registration. A default of COMPLETE would let a caller
        // that never evaluated coverage read as if it had.
        std::string coverageResult{"UNKNOWN"};
        std::string state{"BUILDING"};         // BUILDING | FROZEN | PARTIAL | DELIVERED | APPLIED | STALE | FAILED | BLOCKED
        std::string canonicalPayload;
        std::string contextDigest;
        std::string sourceManifestJson{"[]"};
        std::string omittedDependenciesJson{"[]"};
        std::string errorMessage;
        std::string createdAtUtc;
        std::string updatedAtUtc;
    };

    struct ContextApplicationRecord
    {
        std::string applicationId;
        std::string snapshotId;
        std::string projectId;
        std::uint64_t approvedEpoch{0};
        std::string contextDigest;
        std::string cliKey;       // "hermes" | "kilo-code" | "claude-code"
        std::string sessionId;
        std::string state;        // BUILDING | FROZEN | DELIVERED | APPLIED | STALE | FAILED | BLOCKED
        std::string envelopeId;
        std::string observationMethod;
        std::string errorMessage;
        std::string appliedAtUtc;
        std::string updatedAtUtc;
    };

    // A single-use challenge for one CLI's plan-application claim. It is bound
    // to the whole barrier identity and is consumed at most once. `state` is
    // ISSUED | CONSUMED | EXPIRED; a CONSUMED nonce is never returned to ISSUED.
    struct PlanApplicationNonceRecord
    {
        std::string nonce;   // 32 CSPRNG bytes, lowercase hex
        std::string barrierId;
        std::string projectId;
        std::string requestId;
        std::string cliKey;  // "hermes" | "kilo-code" | "claude-code"
        std::string sessionId;
        std::uint64_t approvedEpoch{0};
        std::uint64_t graphRevision{0};
        std::string planDigest;
        std::string contextDigest;
        std::string snapshotDigest;
        std::string state;   // ISSUED | CONSUMED | EXPIRED
        std::string consumedReceiptId;
        std::string issuedAtUtc;
        std::string consumedAtUtc;
    };

    // A controller-issued receipt. `receiptState` is APPLIED | ACK_ONLY | BLOCKED
    // and only APPLIED can count toward the all-three barrier. `observationMethod`
    // records the exact basis of the verdict and `evidenceDigest` binds it to the
    // observed bytes.
    struct PlanApplicationReceiptRecord
    {
        std::string receiptId;
        std::string barrierId;
        std::string projectId;
        std::string requestId;
        std::string cliKey;
        std::string sessionId;
        std::uint64_t approvedEpoch{0};
        std::uint64_t graphRevision{0};
        std::string planDigest;
        std::string contextDigest;
        std::string snapshotDigest;
        std::string nonce;
        std::string receiptState;
        std::string observationMethod;
        std::string evidenceDigest;
        std::string failureReasonEn;
        std::string appliedAtUtc;
        std::string createdAtUtc;
    };

    struct PlanApplicationEvidenceResult
    {
        bool ok{false};
        bool duplicate{false};
        bool replayed{false};
        bool nonceAccepted{false};
        std::string errorCode;
        std::string reasonEn;
        std::optional<PlanApplicationReceiptRecord> receipt;
        std::optional<PlanApplicationNonceRecord> nonce;
    };

    struct SynchronizationBarrierStatus
    {
        bool allApplied{false};
        bool snapshotFound{false};
        bool snapshotValid{false};
        // The stored coverage label, repeated. It is a projection of a claim,
        // not a re-derivation; see QueryContextBarrier.
        bool completeCoverage{false};
        std::string snapshotId;
        std::string projectId;
        std::uint64_t approvedEpoch{0};
        std::string contextDigest;
        std::vector<ContextApplicationRecord> applications;
        std::vector<std::string> missingOrStaleClis;
        std::string reasonEn;
    };

    // Exact CLI session identities a context barrier query must attribute an
    // application to. An empty field places no expectation on that CLI, which is
    // the earlier CLI-only matching. A non-empty field means only an APPLIED
    // application from that session counts for the CLI.
    struct ContextSessionExpectation
    {
        std::string hermesSessionId;
        std::string kiloCodeSessionId;
        std::string claudeCodeSessionId;
    };

    // One owner record relevant to a closure request. `blockerClass` is the
    // machine-readable class, `owner` the service that owns the record and
    // `recordId` the exact row identity, so a refusal names what must settle
    // instead of only saying that something did.
    struct ProjectClosureBlocker
    {
        std::string blockerClass; // ACTIVE_LEASE | RUNNING_PROCESS | PUBLICATION_IN_FLIGHT | UNKNOWN_OPERATION_OUTCOME | COUNCIL_ROUND_IN_FLIGHT | PENDING_QUESTION | PENDING_APPROVAL
        std::string owner;      // AGENT_GATEWAY | COUNCIL_ENGINE | MESSAGE_CONTRIBUTION_SERVICE | PROJECT_SERVICE | REQUIREMENT_SERVICE | TASK_DAG_ENGINE | WORK_REQUEST_AUTHORITY_SERVICE | WORKSPACE_MANAGER
        std::string recordType; // AgentSession | CleanupJournal | CommandReceipt | CouncilRound | Lease | MaterialQuestion | PendingSubmission | PublicationJournal | Requirement | WorkRequest
        std::string recordId;
        std::string state;
        std::string reasonEn;
    };

    struct ProjectClosureCheck
    {
        bool projectFound{false};
        bool alreadyClosed{false};
        bool canClose{false};
        int currentVersion{0};
        std::uint64_t approvedEpoch{0};
        // Records that keep the project from closing.
        std::vector<ProjectClosureBlocker> blockers;
        // Pending questions and approvals: reported and preserved, never blocking.
        std::vector<ProjectClosureBlocker> pendingItems;
        std::string summaryEn;
    };

    struct ProjectClosureOutcome
    {
        bool ok{false};
        bool staleVersion{false};
        bool alreadyInTargetState{false};
        bool refusedQuiescence{false};
        int version{0};
        std::string closureId;
        std::vector<ProjectClosureBlocker> blockers;
        std::vector<ProjectClosureBlocker> pendingItems;
        std::string reasonEn;
    };

    struct ProjectClosureRecord
    {
        std::string closureId;
        std::string projectId;
        std::string action; // BEGIN_CLOSE | COMMIT_CLOSE | ABORT_CLOSE | REOPEN
        std::string operationId;
        int expectedVersion{0};
        int resultingVersion{0};
        std::string predecessorClosureId;
        std::uint64_t fenceGeneration{0};
        std::string blockersJson{"[]"};
        std::string reasonEn;
        std::string recordedAtUtc;
    };

    struct TaskRecord
    {
        std::string taskId;
        std::string projectId;
        std::uint64_t approvedEpoch{0};
        std::uint64_t graphRevision{0};
        std::string taskContractDigest;
        std::string state{"PROPOSED"}; // PROPOSED | AUTHORIZED | WAITING_DEPENDENCY | READY | RUNNING | VERIFYING | COMPLETED | FAILED | BLOCKED | CANCELLED | INVALIDATED
        std::string assignedCli;
        std::uint64_t recordVersion{1};
        std::string createdAtUtc;
        std::string updatedAtUtc;
        std::string workRequestId;
        std::string snapshotDigest;
        std::string dependenciesJson{"[]"};
        std::string readScopeJson{"[]"};
        std::string writeScopeJson{"[]"};
        std::string forbiddenPathsJson{"[]"};
        std::string allowedCapabilitiesJson{"[]"};
        std::string blockingCriteriaJson{"[]"};
        bool writeCapable{true};
        std::uint64_t maxActiveDurationMs{3600000ULL};
        std::uint64_t attemptSequence{0};
        std::string activeAttemptId;
        std::string activeLeaseId;
        std::uint64_t minimumValidFencingVersion{1};
        std::string lastErrorEn;
    };

    struct LeaseRecord
    {
        std::string leaseId;
        std::string projectId;
        std::string taskId;
        std::string attemptId;
        std::string cliKey;
        std::string sessionId;
        std::uint64_t approvedEpoch{0};
        std::uint64_t fencingVersion{1};
        std::string state{"REQUESTED"}; // REQUESTED | ACTIVE | EXPIRING | EXPIRED | REVOKING | REVOKED | RELEASED | UNKNOWN | BLOCKED
        std::uint64_t consumedActiveMs{0};
        std::string createdAtUtc;
        std::string updatedAtUtc;
        std::uint64_t recordVersion{1};
        std::uint64_t renewCount{0};
        bool fenced{false};
        std::uint64_t issuedAtActiveMs{0};
        std::uint64_t expiresAtActiveMs{0};
        std::uint64_t maxExpiresAtActiveMs{0};
        std::string lastErrorEn;
    };

    // Upper bound on rows returned per table by one task-graph read. A read that
    // reaches it reports complete=false instead of truncating silently, so a
    // dependency view can state that it is incomplete rather than infer a
    // missing task from a bounded list. 10,000 rows is far above any real
    // project's task count while still bounding memory and statement time.
    constexpr std::size_t kTaskGraphRowBound = 10000;

    // One project-scoped read of the durable task graph: every task row and
    // every lease row for a single project, taken from one SQLite read
    // transaction so a lease cannot be read against a task list that does not
    // contain its task. Rows are ordered deterministically. `complete` is
    // false only when a table reached kTaskGraphRowBound.
    struct TaskGraphSnapshot
    {
        std::string projectId;
        std::vector<TaskRecord> tasks;
        std::vector<LeaseRecord> leases;
        bool complete{true};
        std::string incompleteReasonEn;
    };

    // ------------------------------------------------------------------
    // Schema v7: Unified Durable State (Council, Requirements/Decisions,
    // PlanSync, Fencing, Holds, Handoff #9, WorkflowRuns, Workspaces,
    // Evidence, Validation/Repair, PublicationJournal, DeliverySummary)
    // ------------------------------------------------------------------

    struct FencingWatermarkRecord
    {
        std::string scopeKey;
        std::string projectId;
        std::string taskId;
        std::uint64_t minValidFencingVersion{1};
        std::uint64_t nextFencingVersion{1};
        std::string updatedAtUtc;
    };

    struct SchedulingHoldRecord
    {
        std::string holdId;
        std::string projectId;
        std::string holdKind;
        std::string ownerId;
        bool active{true};
        std::string reasonEn;
        std::string createdAtUtc;
        std::string releasedAtUtc;
    };

    struct HandoffStorageRecord
    {
        std::string handoffId;
        std::string idempotencyKey;
        std::string requestDigest;
        std::string projectId;
        std::string cliKey;
        std::string sourceSessionId;
        std::string successorSessionId;
        std::string rejectedSuccessorsJson{"[]"};
        std::uint64_t approvedEpoch{0};
        std::uint64_t graphRevision{0};
        std::string snapshotDigest;
        std::string affectedOperationsJson{"[]"};
        std::string state{"ABSENT"};
        std::string resumeTargetPhase{"FENCING_SOURCE"};
        bool holdActive{false};
        std::uint64_t recordVersion{0};
        std::uint64_t startedAtActiveMs{0};
        std::uint64_t deadlineActiveMs{0};
        bool sourceLeasesFenced{false};
        std::uint64_t sourceFenceFloor{0};
        bool sourceRetiredByGateway{false};
        bool sourceEffectsCeased{false};
        bool successorProbed{false};
        bool contextAndBarrierApplied{false};
        std::string blockedErrorCode;
        std::string blockedMessageEn;
        std::string updatedAtUtc;
    };

    struct ExecutionStorageRecord
    {
        std::string executionId;
        std::string projectId;
        std::string taskId;
        std::string attemptId;
        std::string leaseId;
        std::uint64_t fencingVersion{0};
        std::string cliKey;
        std::string operationProfile;
        std::string confinementMode;
        std::string intentDigest;
        std::string state{"INTENDED"}; // INTENDED | LAUNCHED | EXITED | TIMED_OUT | CANCELLED | FAILED | UNKNOWN
        std::uint32_t processId{0};
        std::uint32_t exitCode{0};
        std::uint32_t effectiveIntegrityRid{0};
        bool isRestrictedToken{false};
        bool isAppContainer{false};
        std::string startedAtUtc;
        std::string completedAtUtc;
        std::string diagnosticEn;
    };

    struct WorkflowRunRecord
    {
        std::string workflowId;
        std::string projectId;
        std::string contributionId;
        std::string submissionId;
        std::string requestId;
        std::string workKind;
        std::string phase;
        std::uint64_t approvedEpoch{0};
        std::uint64_t graphRevision{0};
        std::string contextDigest;
        bool active{true};
        std::string blockedReasonEn;
        std::string updatedAtUtc;
    };

    struct TaskWorkspaceStorageRecord
    {
        std::string workspaceId;
        std::string projectId;
        std::string taskId;
        std::string attemptId;
        std::string canonicalProjectRoot;
        std::string stagingRoot;
        std::string allowedWriteScopeJson{"[]"};
        std::string forbiddenPathsJson{"[]"};
        std::string baselineJson{"{}"};
        bool active{false};
        std::string updatedAtUtc;
    };

    struct EvidenceManifestStorageRecord
    {
        std::string manifestId;
        std::string projectId;
        std::string taskId;
        std::string attemptId;
        std::uint64_t fencingVersion{0};
        std::string manifestDigest;
        std::string payloadJson;
        std::string createdAtUtc;
    };

    struct ValidationVerdictStorageRecord
    {
        std::string matrixId;
        std::string projectId;
        std::string taskId;
        std::string attemptId;
        std::string workKind;
        std::string state{"PENDING"};
        bool allBlockingPassed{false};
        std::string manifestDigest;
        std::string payloadJson;
        std::string createdAtUtc;
    };

    struct RepairAttemptStorageRecord
    {
        std::string repairId;
        std::string projectId;
        std::string taskId;
        std::string attemptId;
        std::uint64_t attemptNumber{0};
        std::string state{"DIAGNOSED"};
        std::string failureSignature;
        std::string payloadJson;
        std::string createdAtUtc;
    };

    struct PublicationJournalStorageRecord
    {
        std::string publicationId;
        std::string projectId;
        std::string taskId;
        std::string attemptId;
        std::uint64_t fencingVersion{0};
        std::string state{"INTENDED"};
        std::string journalDirectory;
        std::string payloadJson;
        std::string createdAtUtc;
        std::string updatedAtUtc;
    };

    struct DeliverySummaryStorageRecord
    {
        std::string summaryId;
        std::string publicationId;
        std::string projectId;
        std::string taskId;
        std::string attemptId;
        std::string disposition{"FAILED"};
        std::string cardTitleEn;
        std::string summaryEn;
        std::string payloadJson;
        std::string createdAtUtc;
    };

    // ------------------------------------------------------------------
    // UXE-08 research records.
    //
    // These are durable records that a future authorized research operation
    // would write. They neither perform, authorize nor simulate research, and
    // the research engine that would produce them does not exist yet. A source
    // citation attributes a claim to an observed origin and content hash; the
    // viewer projection (ResearchViewerProjection.h) derives source
    // independence, contradiction and remaining uncertainty from these records
    // alone and never from agent prose.
    // ------------------------------------------------------------------
    struct ResearchSourceCitation
    {
        std::string title;        // English label describing the source
        std::string origin;       // e.g. "repository", "web", "document"
        std::string pathOrUrl;    // canonical path identity or URL identity
        std::size_t startLine{0};  // 1-based inclusive; 0 when not line-addressed
        std::size_t endLine{0};    // 1-based inclusive; 0 when not line-addressed
        std::string sha256;       // lowercase hex of the cited bytes; empty when unhashed
        bool verified{false};     // true only from an actual verification observation
        std::string accessedAtUtc;
    };

    struct ResearchSessionStorageRecord
    {
        std::string sessionId;
        std::string projectId;
        std::string questionId;   // request/question identity
        std::string questionEn;
        std::string authorizedScopeDigest;
        std::uint64_t approvedEpoch{0};
        std::string contextDigest;
        std::vector<std::string> participatingClis;
        // Research workflow status: PLANNED | RUNNING | PARTIAL | COMPLETE |
        // BLOCKED | UNKNOWN. This is a status field on a research record, not
        // an additional authoritative state machine (AGENTS.md §4.3).
        std::string state;
        std::string createdAtUtc;
        std::string updatedAtUtc;
    };

    struct ResearchFindingStorageRecord
    {
        std::string findingId;
        std::string sessionId;
        std::string projectId;
        std::string producingCli; // "hermes" | "kilo-code" | "claude-code"
        std::string claimEn;
        std::vector<ResearchSourceCitation> sources;
        std::string freshnessUtc;
        // VERIFIED | UNVERIFIED | STALE | CONTRADICTED | UNAVAILABLE
        std::string verificationState;
        // Identity of the finding this one contradicts; empty when none.
        std::string contradictionFindingId;
        std::string createdAtUtc;
        std::string updatedAtUtc;
    };

    // Schema v8: the durable owner record for one research assignment, owned by
    // the Work-Request authority service. It records which question was
    // authorized, at which approved project epoch and context digest, under
    // which authorized scope, with what evidence and budget requirements. A
    // state value (AUTHORIZED | CONSUMED | REVOKED | STALE) is a field on this
    // record, not an additional authoritative state machine (AGENTS.md §4.3).
    // Recording an assignment neither performs research nor grants a capability
    // beyond the scope digest it names.
    struct ResearchAssignmentStorageRecord
    {
        std::string assignmentId;
        std::string projectId;
        std::string questionId;
        std::string questionEn;
        std::uint64_t approvedEpoch{0};
        std::string contextDigest;
        std::string authorizedScopeDigest;
        std::string researchScope;
        std::string evidenceRequirements;
        std::string budgetRequirements;
        std::string state;  // AUTHORIZED | CONSUMED | REVOKED | STALE
        std::string authorizationCommandId;
        std::string policyRuleId;
        std::string createdAtUtc;
        std::string updatedAtUtc;
    };

    struct CouncilDecisionPointStorageRecord
    {
        std::string decisionPointId;
        std::string projectId;
        std::uint64_t projectPointOrdinal{0};
        std::string triggerKey;
        int triggerClass{0};
        std::string normalizedSubject;
        std::string questionEn;
        std::uint64_t approvedEpoch{0};
        std::string contextDigest;
        std::string affectedAuthorityIdsJson{"[]"};
        std::string baselineContractDigest;
        std::string predecessorDecisionId;
        bool terminal{false};
        int terminalOutcome{0};
        std::uint32_t currentRoundNumber{1};
        std::string roundIdsJson{"[]"};
        std::string createdAtUtc;
    };

    struct CouncilRoundStorageRecord
    {
        std::string roundId;
        std::string decisionPointId;
        std::string projectId;
        std::uint32_t roundNumber{1};
        int phase{0};
        int externalOutcome{0};
        std::string payloadJson;
        std::string updatedAtUtc;
    };

    struct RequirementStorageRecord
    {
        std::string requirementId;
        std::string projectId;
        std::uint64_t version{1};
        std::uint64_t approvedEpoch{0};
        std::string contextDigest;
        std::string sourceContributionId;
        std::string sourceWorkRequestId;
        std::string title;
        std::string statement;
        std::string acceptanceCriteriaJson{"[]"};
        std::string linkedDecisionIdsJson{"[]"};
        std::string status{"PROPOSED"};
        std::string predecessorRequirementId;
        std::string approvalId;
        std::string recordDigest;
        std::string createdAtUtc;
        std::string updatedAtUtc;
    };

    struct DecisionStorageRecord
    {
        std::string decisionId;
        std::string projectId;
        std::string decisionPointId;
        std::string sourceRoundId;
        std::string sourceOutcome;
        std::uint64_t version{1};
        std::uint64_t approvedEpoch{0};
        std::string contextDigest;
        std::string question;
        std::string resolution;
        std::string rationale;
        std::string alternativesJson{"[]"};
        std::string rejectedAlternativesJson{"[]"};
        std::string residualRisksJson{"[]"};
        std::string claimIdsJson{"[]"};
        std::string positionIdsJson{"[]"};
        std::string evidenceIdsJson{"[]"};
        std::string synthesisId;
        std::string synthesisDigest;
        std::string evaluationMatrixDigest;
        std::string authorityCommandId;
        std::string userApprovalId;
        std::string disposition{"OPEN"};
        std::string affectedRequirementIdsJson{"[]"};
        std::string affectedContractIdsJson{"[]"};
        std::string affectedTaskIdsJson{"[]"};
        std::string predecessorDecisionId;
        bool quarantined{false};
        std::string quarantineReasonEn;
        std::string schemaVersion{"1.0.0"};
        std::string recordDigest;
        std::string createdAtUtc;
    };

    struct DecisionValidityStorageRecord
    {
        std::string assessmentId;
        std::string projectId;
        std::string decisionId;
        std::uint64_t evaluatedEpoch{0};
        bool valid{false};
        bool staleEvidence{false};
        bool requirementConflict{false};
        bool quarantined{false};
        std::string invalidatedEvidenceIdsJson{"[]"};
        std::string affectedTaskIdsJson{"[]"};
        std::string summaryEn;
        std::string assessedAtUtc;
    };

    struct WorkRequestStorageRecord
    {
        std::string workRequestId;
        std::string projectId;
        std::string contributionId;
        std::string operationId;
        std::string idempotencyKey;
        std::uint64_t approvedEpoch{0};
        std::string contextDigest;
        std::string normalizedScope;
        std::string requirementIdsJson{"[]"};
        std::string decisionIdsJson{"[]"};
        std::string status{"REQUESTED"};
        std::string authorizationCommandId;
        std::string policyRuleId;
        std::string blockReasonEn;
        std::string recordDigest;
        std::string createdAtUtc;
        std::string updatedAtUtc;
    };

    struct RequestContextSnapshotRow
    {
        std::string snapshotId;
        std::string requestId;
        std::string projectId;
        std::uint64_t approvedEpoch{0};
        std::string requestText;
        std::string attachmentDigestsJson{"[]"};
        std::string contextDigest;
        std::string createdAtUtc;
    };

    struct CliIntakeRow
    {
        std::string intakeId;
        std::string requestId;
        std::string projectId;
        std::string cliKey;
        std::string sessionId;
        std::string snapshotId;
        std::string contextDigest;
        std::string intakeDigest;
        std::string payloadJson;
        std::string submittedAtUtc;
    };

    struct MaterialQuestionRow
    {
        std::string questionId;
        std::string requestId;
        std::string projectId;
        std::string questionTextEn;
        std::string raisedByClisJson{"[]"};
        bool resolved{false};
        bool timedOut{false};
        std::string answerContributionId;
        std::string answerText;
        std::string resolvedAtUtc;
    };

    struct TaskContractDraftRow
    {
        std::string taskId;
        std::string graphId;
        std::string projectId;
        std::string requestId;
        std::uint64_t approvedEpoch{0};
        std::uint64_t graphRevision{0};
        std::string planningSnapshotDigest;
        std::string titleEn;
        std::string scopeEn;
        std::string assignedCli;
        std::string contractDigest;
        std::string payloadJson;
    };

    struct PlanGraphRevisionRow
    {
        std::string graphId;
        std::string projectId;
        std::string requestId;
        std::uint64_t approvedEpoch{0};
        std::uint64_t graphRevision{0};
        std::string planningSnapshotDigest;
        std::string graphDigest;
        std::string createdAtUtc;
        std::vector<TaskContractDraftRow> taskContracts;
    };

    struct EngineeringRequestStorageRecord
    {
        std::string requestId;
        std::string projectId;
        std::string idempotencyKey;
        int currentStep{1};
        std::string payloadJson;
        std::optional<RequestContextSnapshotRow> requestContext;
        std::vector<CliIntakeRow> intakes;
        std::vector<MaterialQuestionRow> questions;
        std::optional<PlanGraphRevisionRow> graphRevision;
    };

    struct CliPlanApplicationRow
    {
        std::string barrierId;
        std::string projectId;
        std::string requestId;
        std::string cliKey;
        std::string sessionId;
        std::uint64_t approvedEpoch{0};
        std::uint64_t graphRevision{0};
        std::string contextDigest;
        std::string receiptId;
        bool verified{false};
        std::string failureReasonEn;
        std::string appliedAtUtc;
    };

    struct SynchronizationBarrierStorageRecord
    {
        std::string barrierId;
        std::string projectId;
        std::string requestId;
        int state{0};
        std::string payloadJson;
        std::vector<CliPlanApplicationRow> applications;
    };

    struct BackupVerificationResult
    {
        bool ok{false};
        bool integrityOk{false};
        bool schemaCompatible{false};
        bool manifestComplete{false};
        bool byteDigestsVerified{false};
        std::string backupPath;
        std::string backupSha256;
        std::uint64_t backupBytes{0};
        int backupSchemaVersion{0};
        std::size_t verifiedAttachments{0};
        std::string reasonEn;
    };

    enum class ProjectStatusFilter { All = 0, Open = 1, Closed = 2 };

    struct CrossProjectRecentProjectsQuery
    {
        size_t pageSize{20};
        size_t offset{0};
        std::string filterText{};
        ProjectStatusFilter statusFilter{ProjectStatusFilter::All};
    };

    struct CrossProjectRecentProjectsResult
    {
        std::vector<ProjectRecord> items;
        bool isComplete{true};
        std::string errorMessage;
        bool hasMore{};
        size_t totalMatching{0};
    };

    struct MessageSearchQuery
    {
        std::string projectId;
        std::string queryText;
        size_t limit{20};
        size_t offset{0};
    };

    struct MessageMatch
    {
        std::string submissionId;
        std::string body;
        std::string createdAt;
    };

    struct MessageSearchResult
    {
        std::vector<MessageMatch> matches;
        size_t totalMatches{0};
        bool hasMore{false};
        bool isComplete{true};
        std::string errorMessage;
    };

    // Bounded history paging for scalable Chat restoration.
    // Keyset pagination uses row_id alone as the authoritative monotonic
    // continuation token (row_id is unique and strictly increasing, so it is a
    // complete cursor by itself). Pages are returned oldest-first, in timeline
    // presentation order.
    struct ContributionsQuery
    {
        std::string projectId;
        size_t limit{50};
        std::int64_t beforeRowId{}; // 0 = newest page; otherwise fetch older messages before this row_id
    };

    struct ContributionsPage
    {
        std::vector<Contribution> items; // oldest-first, matching timeline presentation
        bool hasMore{false};
        std::int64_t oldestRowId{0}; // continuation token for next older page
        std::string errorMessage;
    };

    // History window limits for ContributionsWindow.
    // Default: 25 before (inclusive of center) + 25 after = 50 items total.
    // Justified Maximum: kMaxWindowHalfCount (50) per half, yielding an absolute
    // upper bound of kMaxWindowTotalCount (100) items total (half of ContributionsPaged's
    // 200 hard cap), preventing unbounded memory allocation or SQL execution on extreme counts.
    constexpr size_t kDefaultWindowBeforeCount = 25;
    constexpr size_t kDefaultWindowAfterCount = 25;
    constexpr size_t kMaxWindowHalfCount = 50;
    constexpr size_t kMaxWindowTotalCount = 100;

    // A bounded window of history centered on a row identity, fetched when a
    // saved-message search result points at a message the current page does not
    // hold. The window is small (tens of items), so jumping to an old message
    // never loads the whole history between it and the newest page.
    struct ContributionsWindowQuery
    {
        std::string projectId;
        std::int64_t centerRowId{0};
        size_t beforeCount{kDefaultWindowBeforeCount}; // messages at or older than centerRowId, inclusive (must be >= 1, max 50)
        size_t afterCount{kDefaultWindowAfterCount};   // messages newer than centerRowId, in ascending order (0 is valid, max 50)
    };

    // ------------------------------------------------------------------
    // Action Center read-only projection types.
    // Each item is a projection over authoritative owner records; none is a new
    // durable task store and command availability is not an authorization token.
    // ------------------------------------------------------------------
    enum class ActionCenterKind
    {
        UnresolvedSubmission,   // a Send outcome whose physical result is unknown
        FailedAttachment,       // draft attachment preparation failed or source changed
        ClosedProjectRestriction, // project closed; explicit Reopen Project required
        StorageFailure,         // a storage/recovery failure requiring user action
        UnknownOutcome,         // a physical outcome that could not be reconciled
    };

    struct ActionCenterItem
    {
        std::string itemId;        // stable item identity (projection-level)
        std::string projectId;
        std::string sourceOwner;   // e.g. MESSAGE_CONTRIBUTION_SERVICE, SQLITE_STORAGE
        std::string sourceRecordId;    // authoritative record identity
        std::string sourceRecordVersion;
        ActionCenterKind kind{};
        std::string state;         // LOADING | COMPLETE | PARTIAL | STALE | UNAVAILABLE_OWNER | STORAGE_FAILURE | UNKNOWN_EFFECT | PERMISSION_DENIED
        std::string titleEn;       // English title
        std::string explanationEn; // English explanation
        std::string sourceReference; // human-readable source pointer
        std::string availableAction; // existing action name, if any
        std::string unavailableInfo; // any unavailable/stale information
    };

    struct ActionCenterQuery
    {
        std::string projectId;
        size_t pageSize{50};
        std::string continuationToken;
    };

    struct ActionCenterResult
    {
        std::vector<ActionCenterItem> items;
        bool isComplete{true};
        std::string continuationToken;
        std::vector<std::string> ownerRecordVersions;
        std::string errorMessage;
        bool ownerUnavailable{false};
    };

    // ------------------------------------------------------------------
    // Attachment inspection / read-only detail projection.
    // ------------------------------------------------------------------
    struct AttachmentInspection
    {
        std::string attachmentId;
        std::string projectId;
        std::string sourceRecordId;
        std::string sourceRecordVersion;
        std::string fileName;
        uint64_t fileSize{0};
        std::string sha256;
        std::string detectedType;
        std::string status; // draft status or committed
        std::string storagePath; // managed storage identity, never originalPath for read
        bool isManaged{false};
        bool integrityVerified{false};
        std::string titleEn;
        std::string explanationEn;
        bool previewEligible{false};
        std::string previewUnavailableReasonEn;
        std::string previewContent; // loaded text content when previewEligible is true
    };

    struct AttachmentInspectionQuery
    {
        std::string projectId;
        std::string attachmentId;
    };

    struct AttachmentInspectionResult
    {
        AttachmentInspection inspection;
        bool found{false};
        std::string errorMessage;
        bool ownerUnavailable{false};
    };

    enum class DraftChoice { Automatic, KeepProject, UseSelector };
    struct SelectionCommit
    {
        std::string operationId, requestBytes, proposedId, expectedProject;
        int expectedVersion{-1};
        std::string name, path, filesystemIdentity;
        DraftChoice draftChoice{DraftChoice::Automatic};
        std::string expectedSelectorDraft, expectedTargetDraft;
        std::string creationOperation;
    };
    struct SelectionReceipt
    {
        ProjectRecord project;
        bool collision{}, pending{}, transferred{}, duplicate{};
        std::string selectorDraft;
    };

    // One owner command committed transactionally with its causal outbox
    // envelopes and its receipt. See Storage::CommitCommand.
    //
    // The identity is `operationId` plus `canonicalRequestBytes`: C09 step 4
    // compares canonical bytes, so two spellings of one command are one command
    // and two different commands under one id are a conflict rather than a
    // duplicate.
    struct CommandCommit
    {
        std::string operationId;
        std::string commandId;
        // Canonical bytes of the request as received. Required: without them the
        // idempotency decision would have nothing to compare, and a duplicate
        // would have to be assumed rather than established.
        std::string canonicalRequestBytes;
        std::string owner;
        // UTC, `YYYY-MM-DDTHH:MM:SS.mmmZ`. Supplied rather than generated inside
        // the transaction so a replay records the original time, not the replay's.
        std::string recordedAtUtc;

        // The owner's own mutation. Called inside the transaction, at most once,
        // and only when the identity is new. It returns the resulting record
        // identity and version, which become part of a COMMITTED receipt; a
        // caller with nothing to report returns empty strings and the commit is
        // still recorded.
        //
        // A throw from here rolls the whole transaction back and is reported as a
        // REFUSED receipt, so a partially applied command cannot be recorded as
        // committed.
        std::function<void(std::string& resultRecordId, std::string& resultRecordVersion)> applyMutation;

        // Causal envelopes written in the same transaction, per C09 step 7.
        std::vector<delivery::OutboxEnvelope> envelopes;
        // Domain event identities produced by the mutation, for the receipt.
        std::vector<std::string> eventIds;
        // The physical outcome of whatever effect this command had. Defaults to
        // NOT_STARTED, which is the truthful answer for a pure state change.
        std::string physicalOutcome{ "NOT_STARTED" };
    };

    enum class WriteAdmissionScope
    {
        Ordinary,
        MaintenanceRecovery
    };

    // One owning connection and an OS-visible writer mutex, not a domain authority service.
    // ALL public calls are serialized on the owning connection.
    class Storage final
    {
    public:
        explicit Storage(std::filesystem::path const& file);
        ~Storage();
        Storage(Storage const&) = delete;
        Storage& operator=(Storage const&) = delete;

        static std::filesystem::path DefaultFile();
        std::string BindProject(std::string const& id, std::string const& name, std::string const& canonicalPath, std::string const& filesystemIdentity = "");
        std::optional<ProjectRecord> Project(std::string const& id);
        std::optional<ProjectRecord> ProjectByFilesystemIdentity(std::string const& filesystemIdentity);
        bool HasAnyProjects();
        std::vector<ProjectRecord> RecentProjects(size_t limit = 50);
        CrossProjectRecentProjectsResult QueryRecentProjects(CrossProjectRecentProjectsQuery const& query);
        std::optional<ProjectRecord> ProjectByDomainId(std::string const& id);
        SelectionReceipt CommitSelection(SelectionCommit const& command);
        void TouchProjectOpened(std::string const& projectId);
        void RelocateProject(std::string const& id, std::string const& newCanonicalPath, std::string const& newDisplayName);
        void SaveDraft(std::string const& projectId, std::string const& body);
        // Same write as SaveDraft, but reports whether the project record exists
        // instead of throwing for that one cause. A caller that can recover from a
        // missing binding (navigation) must be able to tell it apart from a store
        // that refused the write, because only the former is unretryable. Every
        // other failure still throws, so no caller can mistake a real refusal for
        // a successful save.
        bool TrySaveDraft(std::string const& projectId, std::string const& body);        void SavePrebindDraft(std::string const& body);
        uint64_t ReservePrebindRevision() noexcept { return ++requestedDraftRevision_; }
        bool SavePrebindDraft(std::string const& body, uint64_t revision);
        std::string GetPrebindDraft();
        void ClearPrebindDraft();
        bool TransferPrebindDraftToProject(std::string const& projectId, bool overwrite = false);

        // Directory creation durable intent, observation and crash reconciliation
        void RecordDirectoryIntent(std::string const& opId, std::string const& parentPath, std::string const& folderName, std::string const& targetPath);
        void RecordDirectoryCreated(std::string const& opId, std::string const& observedIdentity);
        void RecordDirectoryBound(std::string const& opId);
        void RecordDirectoryUncertain(std::string const& opId, std::string const& errorMessage);
        void RecordDirectoryFailed(std::string const& opId, std::string const& errorMessage);
        std::optional<DirectoryOperationRecord> GetDirectoryOperation(std::string const& opId);
        std::vector<DirectoryOperationRecord> UnreconciledDirectoryOperations();
        void ReconcileCrashOperations();

        // One durable pending ID per project until the contribution outcome is known.
        std::string StageSubmission(std::string const& projectId, std::string const& proposedId, std::string const& body);
        std::optional<PendingSubmission> Pending(std::string const& projectId);
        bool SetClosure(std::string const& projectId, int expectedVersion, bool closed);
        SaveDisposition SaveContribution(std::string const& projectId, std::string const& submissionId, std::string const& body);
        SaveDisposition SaveContribution(std::string const& projectId, std::string const& submissionId, std::string const& body, std::vector<AttachmentRecord> const& attachments);
        // Same operation, additionally reporting a safe diagnostic and the proven physical
        // transaction state. Use this overload wherever a failure must be explained to the
        // user or reconciled; the disposition alone cannot distinguish "definitely nothing
        // was written" from "the outcome is unknown".
        SaveDisposition SaveContribution(std::string const& projectId, std::string const& submissionId, std::string const& body, std::vector<AttachmentRecord> const& attachments, SaveContributionDetail& detail);
        SaveDisposition SaveContribution(std::string const& projectId, std::string const& submissionId, std::string const& body, std::vector<AttachmentRecord> const& attachments, SaveContributionDetail& detail, bool isControlOnly);
        ContributionsPage ContributionsPaged(ContributionsQuery const& query);
        std::vector<Contribution> Contributions(std::string const& projectId); // legacy full-load, kept for compatibility
        // Resolves the storage row identity of one saved contribution inside a
        // project, so a search result whose page is not currently loaded can be
        // located and a bounded window containing it fetched. std::nullopt means
        // "no such contribution in this project" — an exact negative, never a guess.
        std::optional<std::int64_t> RowIdForSubmission(std::string const& projectId, std::string const& submissionId);
        // Loads a bounded window of history centered on a row identity. The items
        // are returned oldest-first like ContributionsPaged, with hasMore and
        // oldestRowId continuing the same keyset cursor semantics, so ordinary
        // older-history paging works from a jumped-to window without special cases.
        // An unknown or foreign centerRowId yields an explicit errorMessage.
        ContributionsPage ContributionsWindow(ContributionsWindowQuery const& query);
        MessageSearchResult SearchUserMessages(MessageSearchQuery const& query);
        std::optional<std::string> LastBoundProject();
        std::filesystem::path const& FilePath() const noexcept { return file_; }
        std::filesystem::path ManagedAttachmentRoot() const { return file_.parent_path() / "attachments"; }

        // Attachment draft and committed persistence
        void SaveDraftAttachment(std::string const& projectId, AttachmentRecord const& att);
        void SaveDraftAttachments(std::string const& projectId, std::vector<AttachmentRecord> const& attachments);
        // Removes one draft attachment record and returns the staged path that record
        // owned, so the caller deletes exactly the bytes whose record it removed - never a
        // path it read earlier, which another operation may since have replaced.
        //
        // Returns nullopt when no such record existed. Throws, changing nothing, when the
        // removal is refused because a locked pending submission covers this record.
        //
        // The authorization decision and the removal happen inside ONE serialized section,
        // so no pending submission can appear between "allowed" and "gone". That is what
        // lets a caller treat a successful return as permission to delete the bytes.
        std::optional<std::string> RemoveDraftAttachment(std::string const& projectId, std::string const& attachmentId);

        // Retires a draft attachment record with reference-accounted, serialized byte
        // cleanup (R03/R15). The row removal, the shared-reference accounting and the
        // physical byte removal (through `deleteBytes`, when provided) all happen inside
        // one BEGIN IMMEDIATE transaction under the store mutex, so admission of a new
        // protected reference cannot race with cleanup eligibility: a reference that
        // exists before the transaction is counted, and one admitted afterwards needs the
        // same mutex this operation holds. When other protected records (draft rows of any
        // project, committed attachments) still reference the same recorded staged path,
        // the row is removed but `bytesShared` is reported and the bytes are retained;
        // hash or size equality is never used as ownership proof - only the exact
        // recorded path. A failed deletion rolls the whole removal back, so the record and
        // the bytes stay recoverable, and the English reason names the cause.
        // The physical object whose references were checked. Captured inside the same
        // serialized section that establishes deletion eligibility, so a path that is
        // renamed over, replaced or re-pointed between eligibility and the delete call
        // is detectable: the deleter compares this against the object its own open
        // handle actually names. A path spelling proves nothing about identity; this
        // does, because it is the volume serial plus the file index Windows assigned to
        // the object, not its name.
        struct StagedObjectIdentity
        {
            bool valid{false};
            unsigned long volumeSerial{0};
            unsigned long long fileIndex{0};

            bool operator==(StagedObjectIdentity const& o) const noexcept
            {
                return valid && o.valid && volumeSerial == o.volumeSerial && fileIndex == o.fileIndex;
            }
            bool operator!=(StagedObjectIdentity const& o) const noexcept
            {
                return !(*this == o);
            }
        };


        struct DraftAttachmentRemoval
        {
            bool recordFound{false};
            bool recordRemoved{false};
            std::string stagedPath;
            bool bytesShared{false};
            bool bytesRemoved{false};
            std::string reasonEn;
        };
        // `expected` is the identity captured at eligibility. A deleter that cannot
        // prove the object it is about to remove is that object must refuse and return
        // false: refusing retains bytes, which is always recoverable, while removing a
        // substituted object is not.
        using StagedBytesDeleter = std::function<bool(std::string const& stagedPath, StagedObjectIdentity const& expected, std::string* reasonEn)>;
        DraftAttachmentRemoval RemoveDraftAttachmentGuarded(std::string const& projectId, std::string const& attachmentId, StagedBytesDeleter const& deleteBytes);
        // Removes every draft attachment record of the project and returns the staged paths
        // they owned, under the same authorization rule and the same serialization.
        std::vector<std::string> ClearDraftAttachments(std::string const& projectId);

        // Result of the guarded whole-set clear: `stagedPaths` lists exactly the paths
        // whose bytes this operation removed, `sharedPaths` lists paths retained because
        // other protected records still reference them, and `reasonEn` carries a precise
        // English diagnostic when a deletion failed (the rows are still retired, the
        // leftover bytes stay untracked and reclaimable by reconciliation, exactly like
        // the non-guarded clear).
        struct DraftAttachmentClear
        {
            std::vector<std::string> stagedPaths;
            std::vector<std::string> sharedPaths;
            std::string reasonEn;
        };
        DraftAttachmentClear ClearDraftAttachmentsGuarded(std::string const& projectId, StagedBytesDeleter const& deleteBytes);

        // Retires one interrupted PREPARING record under the SAME serialization as
        // admission, in three ordered phases: a committed eligibility-and-intent
        // transaction with no physical effect, then the removal outside any transaction,
        // then a committed outcome.
        //
        // The ordering is the point. An earlier version did all three inside one
        // uncommitted transaction, which the mutex made thread-safe but not durable: a
        // refused COMMIT restored the record while the bytes were already gone and
        // discarded the only evidence of the removal with the rollback. The intent is
        // therefore committed before the irreversible step, so an interruption at any
        // boundary leaves either nothing done or a durable record of what was started.
        //
        // This replaces a caller-side "count references, then delete the file, then
        // retire the record" sequence. Those three steps were separate calls with the
        // store mutex released between them, so a protected reference admitted in the
        // window made the count stale and the delete removed bytes a live record had
        // just been told it could rely on. Here admission needs the same mutex, so it
        // either completes before eligibility (and is counted) or begins after the
        // deletion (and is refused by the cleanup tombstone this operation records).
        //
        // A record that another protected record still references is left completely
        // untouched, record and bytes, so a later pass can reconsider it. A failed or
        // unknown removal also leaves the record in place, so the failure stays visible
        // and retryable instead of orphaning bytes silently.
        struct PreparationRetirement
        {
            bool recordFound{false};
            bool recordRetired{false};
            bool bytesRetained{false};
            bool bytesRemoved{false};
            std::string reasonEn;
        };
        PreparationRetirement RetireInterruptedPreparationGuarded(
            std::string const& projectId,
            std::string const& attachmentId,
            StagedBytesDeleter const& deleteBytes);

        // Removes one staged file that no protected record names, deciding and deleting
        // under one mutex, with the tombstone committed before the removal.
        //
        // Reconciliation used to build a set of tracked paths from a capped project
        // listing and then delete anything the set did not contain. A capped listing is
        // not complete reference coverage, and the set was a snapshot: a reference
        // admitted after the snapshot and before the delete was invisible to it. Here
        // the reference query is uncapped and runs against the tables themselves, and it
        // runs immediately before the removal under the mutex admission needs.
        //
        // The tombstone is committed in a transaction that performs no physical effect.
        // Recording it in the same transaction as the removal would let a refused COMMIT
        // erase the only thing that stops a later READY admission from claiming bytes that
        // no longer exist.
        struct UntrackedStagedDeletion
        {
            bool referenced{false};
            bool removed{false};
            std::string reasonEn;
        };
        UntrackedStagedDeletion RemoveUntrackedStagedFileGuarded(
            std::string const& projectId,
            std::string const& stagedPath,
            StagedBytesDeleter const& deleteBytes);

        // One durable cleanup intent and its observed outcome. A cleanup that removed
        // bytes is not "transactional" just because a mutex or a SQL transaction was
        // involved: SQLite rollback cannot restore a deleted file. The intent is
        // therefore recorded durably BEFORE the bytes are touched and resolved after, so
        // a process that dies at either boundary leaves a record that the next open can
        // reconcile instead of a silent inconsistency.
        struct CleanupRecoveryOutcome
        {
            std::string stagedPath;
            std::string projectId;
            std::string state;
            bool bytesPresent{false};
            bool resolved{false};
            std::string reasonEn;
        };
        // Reconciles cleanup intents left unresolved by an earlier process. Idempotent:
        // running it twice changes nothing the second time. It never deletes bytes; it
        // records what it observed and leaves a resolution decision to the owning layer.
        //
        // The constructor calls this while opening an existing store, so in production a
        // caller does not invoke it for automatic recovery - a reopened store has already
        // reconciled. It stays public because an explicit re-check is a legitimate
        // operation and because tests assert the automatic path produces the same state.
        std::vector<CleanupRecoveryOutcome> RecoverInterruptedCleanups();

        // Read-only projection of the cleanup journal, so the recorded intent, its state
        // and its diagnostic can be inspected without opening the database directly.
        struct CleanupJournalEntry
        {
            std::string projectId;
            std::string stagedPath;
            std::string state;
            std::string reasonEn;
        };
        std::vector<CleanupJournalEntry> CleanupJournal();
        std::vector<AttachmentRecord> GetDraftAttachments(std::string const& projectId);
        std::vector<AttachmentRecord> GetAttachmentsForContribution(std::string const& submissionId);
        std::vector<AttachmentRecord> GetCommittedAttachmentsForProject(std::string const& projectId);
        // Counts every protected reference, across all projects, that points at the same
        // filesystem object as `path`. Equivalence is filesystem-level (case-variant and
        // dot-segment spellings count). Unknown or uncanonicalizable paths fail closed
        // (return a large sentinel so nothing is treated as unprotected). Used by cleanup
        // and reconciliation to prove a byte range is unreferenced before deletion.
        int CountProtectedReferences(std::string const& path);
        int CountProtectedReferencesExcluding(std::string const& path, std::string const& projectId, std::string const& attachmentId);
        static std::string ComputeAttachmentManifest(std::vector<AttachmentRecord> const& attachments);

        // Action Center: read-only projection over owner records.
        ActionCenterResult QueryActionCenter(ActionCenterQuery const& query);
        // Attachment inspection: read-only detail projection.
        AttachmentInspectionResult InspectAttachment(AttachmentInspectionQuery const& query);

        // ------------------------------------------------------------------
        // Gate I1: durable delivery, transactional receipts and replay.
        //
        // ORDERING IS THE CONTRACT. C09's owner transaction protocol writes the
        // outbox envelope and the command receipt inside the same transaction as
        // the owner's state change. That is why these entry points are shaped as
        // "commit a command" rather than "insert an envelope": a caller that
        // commits its state change first and then asks for an envelope to be
        // recorded has already lost the guarantee, because the window between the
        // two commits is where the process dies.
        //
        // Every entry point here performs its own BEGIN IMMEDIATE ... COMMIT and
        // calls AdmitWrite_locked before any statement is prepared, per AGENTS.md
        // §11. A refusal leaves no row behind.
        // ------------------------------------------------------------------

        // Commits one owner command: the caller's mutation, its causal outbox
        // envelope(s), and the receipt, in one transaction.
        //
        // `applyMutation` is the owner's own write, executed inside the
        // transaction after idempotency and before the envelope. It runs at most
        // once: a duplicate identity short-circuits before it is called.
        //
        // Returns the receipt that was actually persisted. A DUPLICATE receipt
        // links the original; a REFUSED receipt records why and changes nothing.
        delivery::CommandReceipt CommitCommand(CommandCommit const& command);

        // Admits one received envelope. Durable admission precedes any receiver
        // effect, which is what makes at-least-once delivery safe to apply. A
        // second admission of the same envelope id is a no-op reported as such,
        // not an error: the sender is entitled to retry.
        bool AdmitInboxEnvelope(delivery::OutboxEnvelope const& envelope);

        // Reads the receipt for an operation, for a caller reconciling a lost
        // result. This is a read: it never interprets a missing row as "nothing
        // happened", because absence of a receipt means the outcome is unknown.
        std::optional<delivery::CommandReceipt> ReceiptForOperation(std::string const& operationId);

        // Queued envelopes for a project in sequence order, so a dispatcher can
        // deliver them. Read-only.
        std::vector<delivery::OutboxEnvelope> QueuedOutbox(std::string const& projectId, std::size_t limit = 100);

        // Records a receiver acknowledgement. A dispatched envelope is not a
        // delivered one, and only this moves it: C09 is explicit that an ACK
        // means receipt and persistence, never execution.
        bool MarkEnvelopeDispatched(std::string const& envelopeId);

        // The highest sequence delivered in an ordering scope, for gap detection.
        std::uint64_t LastDeliveredSequence(std::string const& orderingScope);

        // ------------------------------------------------------------------
        // Three-CLI Pins, Project-Scoped Sessions & Conversational Turns
        // ------------------------------------------------------------------
        static std::string WriterCliForOrdinal(std::uint64_t turnOrdinal);
        void SaveCliPin(CliPinRecord const& pin);
        void ClearCliPin(std::string const& cliKey);
        std::vector<CliPinRecord> LoadCliPins();

        void UpsertAgentSession(AgentSessionRecord const& session);
        std::vector<AgentSessionRecord> LoadAgentSessions(std::string const& projectId);
        void SetProjectStopHold(std::string const& projectId, bool stopHold,
                                std::string const& sessionStateOnHold = "STOPPED",
                                std::string const& reason = "");
        std::size_t ReconcileSessionsOnLaunch();

        ChatTurnRecord AllocateChatTurn(std::string const& projectId,
                                        std::string const& contributionId,
                                        std::string const& submissionId,
                                        std::uint64_t approvedEpoch,
                                        std::string const& contextDigest);
        std::optional<ChatTurnRecord> LoadChatTurnBySubmission(std::string const& submissionId);
        std::vector<ChatTurnRecord> LoadChatTurns(std::string const& projectId);
        void UpdateChatTurnState(std::string const& turnId,
                                 std::string const& newState,
                                 std::string const& failureReason = "",
                                 int revisionCount = -1);

        void SaveAgentChatResponse(AgentChatResponseRecord const& response,
                                   std::vector<std::string> const& allowedTokens = {});
        std::vector<AgentChatResponseRecord> LoadAgentChatResponses(std::string const& turnId);

        void SaveChatReplyDraft(ChatReplyDraftRecord const& draft,
                                std::vector<std::string> const& allowedTokens = {});
        std::vector<ChatReplyDraftRecord> LoadChatReplyDrafts(std::string const& turnId);

        void SaveChatReplyReview(ChatReplyReviewRecord const& review,
                                 std::vector<std::string> const& allowedTokens = {});
        std::vector<ChatReplyReviewRecord> LoadChatReplyReviews(std::string const& draftId);

        ConsolidatedChatReplyRecord FinalizeConsolidatedReply(std::string const& turnId,
                                                              std::vector<std::string> const& allowedTokens = {});
        std::vector<ConsolidatedChatReplyRecord> LoadConsolidatedReplies(std::string const& projectId);

        // ------------------------------------------------------------------
        // Schema v6: MCF-v2 Extended Envelope, Retry, ACK, Dead-Letter & Replay
        // ------------------------------------------------------------------
        delivery::CommandReceipt EnqueueMcfEnvelope(CommandCommit const& command, McfOutboxRecord const& record);
        std::optional<McfOutboxRecord> LoadMcfOutboxEnvelope(std::string const& envelopeId);
        std::vector<McfOutboxRecord> LoadDueMcfOutbox(std::string const& projectId, std::string const& nowUtc = "", std::size_t limit = 100);
        bool BeginMcfOutboxAttempt(std::string const& envelopeId, std::string const& nowUtc);
        bool AcknowledgeMcfOutboxEnvelope(std::string const& envelopeId, std::string const& nowUtc);
        bool RecordMcfOutboxFailure(std::string const& envelopeId, std::string const& outcome,
                                    std::string const& errorMessage, std::string const& nextRetryAtUtc,
                                    int maxRetries, std::string const& nowUtc);
        // The age bound is checked inside the same serialized transaction as the
        // state change: `createdBeforeUtc` is the youngest creation time still
        // eligible (now minus the contract's five minutes), compared with the
        // durable created_at_utc. An empty or non-canonical value fails closed.
        bool ExpireDisposableMcfEnvelope(std::string const& envelopeId, std::string const& nowUtc,
                                         std::string const& createdBeforeUtc);
        // Resolves one outbox row left in SENDING by a crash. One exact evidence
        // query and one transaction: there is no retry and no second transport
        // invocation.
        McfSendingReconcileResult ReconcileMcfOutboxSending(std::string const& envelopeId,
                                                            std::string const& nowUtc = "");
        // `authorizationRef` is the explicit action that authorized the replay.
        // It is required and is recorded durably with the successor link.
        std::optional<McfOutboxRecord> ReplayDeadLetterMcfEnvelope(
            std::string const& deadLetterEnvelopeId, std::string const& newEnvelopeId,
            std::string const& currentApprovedEpoch, std::string const& authorizationRef,
            std::string const& nowUtc);
        std::vector<McfOutboxAttemptRecord> LoadMcfOutboxAttempts(std::string const& envelopeId);
        std::vector<McfDeadLetterRecord> LoadMcfDeadLetters(std::string const& projectId);
        std::optional<McfInboxReceiptRecord> LoadMcfInboxReceipt(std::string const& envelopeId);
        McfInboundResult AdmitMcfInboxEnvelope(McfOutboxRecord const& incoming,
                                               McfInboundExpectation const& expected,
                                               std::string const& nowUtc);
        std::size_t SupersedeMcfEnvelopes(std::string const& projectId,
                                          std::string const& reason,
                                          std::optional<std::string> const& approvedEpoch = std::nullopt,
                                          std::optional<std::string> const& contextDigest = std::nullopt,
                                          std::optional<std::string> const& sessionId = std::nullopt);
        std::uint64_t NextMcfOutboxSequence(std::string const& orderingScope);

        // ------------------------------------------------------------------
        // Schema v6: Context Synchronizer Persistence & Barrier Queries
        // ------------------------------------------------------------------
        ContextSnapshotRecord CreateContextSnapshot(ContextSnapshotRecord const& snapshot);
        void UpdateContextSnapshotState(std::string const& snapshotId, std::string const& newState,
                                        std::string const& errorMessage = "");
        std::optional<ContextSnapshotRecord> LoadContextSnapshot(std::string const& snapshotId);
        std::optional<ContextSnapshotRecord> LoadContextSnapshotByDigest(
            std::string const& projectId, std::uint64_t approvedEpoch, std::string const& contextDigest);
        std::vector<ContextSnapshotRecord> LoadContextSnapshots(std::string const& projectId);
        ContextApplicationRecord UpsertContextApplication(ContextApplicationRecord const& application);
        std::optional<ContextApplicationRecord> LoadContextApplication(
            std::string const& snapshotId, std::string const& cliKey, std::string const& sessionId);
        std::vector<ContextApplicationRecord> LoadContextApplicationsForSnapshot(std::string const& snapshotId);
        std::size_t InvalidateProjectContexts(std::string const& projectId,
                                              std::optional<std::uint64_t> approvedEpoch,
                                              std::string const& reason);
        // Raw projection over the stored records. It reports the stored coverage
        // label as `completeCoverage`; it does not re-derive coverage, because
        // Storage is the lowest layer and must not depend on the Context
        // Synchronizer that owns that rule (AGENTS.md §4.1). A caller that needs
        // a validated answer must use ContextSynchronizer::EvaluateBarrier or the
        // SqlitePlanSyncRepository projection, both of which re-derive coverage
        // from the stored manifest. Reading this method's `allApplied` as proof
        // is therefore a mistake, and it is the whole reason the validation was
        // placed above Storage rather than in it.
        SynchronizationBarrierStatus QueryContextBarrier(
            std::string const& projectId, std::uint64_t approvedEpoch, std::string const& contextDigest);
        // Same projection, additionally requiring each CLI's APPLIED application
        // to belong to the named session wherever an expectation is supplied.
        // The three-argument form binds no session and is unchanged.
        SynchronizationBarrierStatus QueryContextBarrier(
            std::string const& projectId, std::uint64_t approvedEpoch, std::string const& contextDigest,
            ContextSessionExpectation const& expectedSessions);
        bool AllThreeContextApplied(
            std::string const& projectId, std::uint64_t approvedEpoch, std::string const& contextDigest);
        bool AllThreeContextApplied(
            std::string const& projectId, std::uint64_t approvedEpoch, std::string const& contextDigest,
            ContextSessionExpectation const& expectedSessions);

        // Nonce-bound plan application evidence. Additive tables within the
        // current compatibility version: created idempotently on open, and an
        // older build ignores them.
        PlanApplicationNonceRecord CreateApplicationNonce(
            PlanApplicationNonceRecord const& nonce);
        std::optional<PlanApplicationNonceRecord> LoadApplicationNonce(
            std::string const& nonce);
        // Verifies the stored nonce still matches every bound field of
        // `expected`, records `receipt` at most once, and consumes the nonce in
        // the same transaction. A replayed nonce links to the original receipt.
        PlanApplicationEvidenceResult RecordPlanApplicationEvidence(
            PlanApplicationNonceRecord const& expected,
            PlanApplicationReceiptRecord const& receipt);
        std::vector<PlanApplicationReceiptRecord> LoadPlanApplicationReceipts(
            std::string const& barrierId);

        // ------------------------------------------------------------------
        // Schema v6/v7: Tasks/Leases, Quiescent Closure, Epoch & Backup Verification
        // ------------------------------------------------------------------
        void UpsertTask(TaskRecord const& task);
        std::optional<TaskRecord> GetTask(std::string const& taskId);
        std::vector<TaskRecord> LoadTasks(std::string const& projectId);
        void UpsertLease(LeaseRecord const& lease);
        // Enforces ONE active lease row per (task_id, attempt_id) and rejects
        // stale fencing_version against tasks/fencing_watermarks inside one transaction.
        bool AdmitSingleLeaseForAttempt(LeaseRecord const& lease, std::string* errorEn = nullptr);
        std::optional<LeaseRecord> GetLease(std::string const& leaseId);
        std::vector<LeaseRecord> LoadLeases(std::string const& projectId);
        // Read-only. Returns only this project's task and lease rows, in one
        // bounded read (see TaskGraphSnapshot). It writes nothing and grants no
        // lease authority; a caller may display it but only the Task/DAG Engine
        // and Policy Engine decide admission.
        TaskGraphSnapshot LoadTaskGraph(std::string const& projectId);
        void SetProjectApprovedEpoch(std::string const& projectId, std::uint64_t approvedEpoch);

        // ------------------------------------------------------------------
        // Schema v7: Fencing Watermarks, Scheduling Holds, Handoffs (#9),
        // Workflow Runs, Task Workspaces, Evidence, Validation/Repair,
        // Publication Journals & Delivery Summaries
        // ------------------------------------------------------------------
        static std::string TaskFencingScopeKey(std::string const& projectId, std::string const& taskId);
        FencingWatermarkRecord UpsertFencingWatermark(FencingWatermarkRecord const& watermark);
        std::optional<FencingWatermarkRecord> GetFencingWatermark(std::string const& scopeKey);
        std::vector<FencingWatermarkRecord> LoadFencingWatermarks(std::string const& projectId);
        std::uint64_t AllocateFencingVersion(std::string const& scopeKey,
                                             std::string const& projectId,
                                             std::string const& taskId = "");
        bool ValidateFencingVersion(std::string const& scopeKey,
                                    std::uint64_t fencingVersion,
                                    std::string* reasonEn = nullptr);
        bool ValidateTaskFencingVersion(std::string const& projectId,
                                        std::string const& taskId,
                                        std::uint64_t fencingVersion,
                                        std::string* reasonEn = nullptr);

        void UpsertSchedulingHold(SchedulingHoldRecord const& hold);
        std::optional<SchedulingHoldRecord> GetSchedulingHold(std::string const& holdId);
        std::vector<SchedulingHoldRecord> LoadSchedulingHolds(std::string const& projectId, bool activeOnly = false);
        std::vector<SchedulingHoldRecord> LoadActiveSchedulingHolds(std::string const& projectId);
        bool ReleaseSchedulingHold(std::string const& holdId, std::string const& reasonEn = "");

        void UpsertHandoff(HandoffStorageRecord const& handoff);
        std::optional<HandoffStorageRecord> GetHandoff(std::string const& handoffId);
        std::optional<HandoffStorageRecord> FindHandoffByIdempotency(std::string const& idempotencyKey);
        std::vector<HandoffStorageRecord> LoadHandoffs(std::string const& projectId);

        void UpsertWorkflowRun(WorkflowRunRecord const& run);
        std::optional<WorkflowRunRecord> GetWorkflowRun(std::string const& workflowId);
        std::vector<WorkflowRunRecord> LoadWorkflowRuns(std::string const& projectId, bool activeOnly = false);

        void UpsertTaskWorkspace(TaskWorkspaceStorageRecord const& workspace);
        std::optional<TaskWorkspaceStorageRecord> GetTaskWorkspace(std::string const& workspaceId);
        std::vector<TaskWorkspaceStorageRecord> LoadTaskWorkspaces(std::string const& projectId);

        void SaveEvidenceManifest(EvidenceManifestStorageRecord const& manifest);
        std::optional<EvidenceManifestStorageRecord> GetEvidenceManifest(std::string const& manifestId);
        std::vector<EvidenceManifestStorageRecord> LoadEvidenceManifests(std::string const& projectId, std::string const& taskId = "");

        void SaveValidationVerdict(ValidationVerdictStorageRecord const& verdict);
        std::optional<ValidationVerdictStorageRecord> GetValidationVerdict(std::string const& matrixId);
        std::vector<ValidationVerdictStorageRecord> LoadValidationVerdicts(std::string const& projectId, std::string const& taskId = "");

        void SaveRepairAttempt(RepairAttemptStorageRecord const& attempt);
        std::vector<RepairAttemptStorageRecord> LoadRepairAttempts(std::string const& projectId, std::string const& taskId = "");

        void UpsertPublicationJournal(PublicationJournalStorageRecord const& journal);
        std::optional<PublicationJournalStorageRecord> GetPublicationJournal(std::string const& publicationId);
        std::vector<PublicationJournalStorageRecord> LoadPublicationJournals(std::string const& projectId);
        std::vector<PublicationJournalStorageRecord> LoadUnreconciledPublicationJournals(std::string const& projectId = "");

        void SaveDeliverySummary(DeliverySummaryStorageRecord const& summary);
        std::optional<DeliverySummaryStorageRecord> GetDeliverySummary(std::string const& summaryId);
        std::vector<DeliverySummaryStorageRecord> LoadDeliverySummaries(std::string const& projectId, std::string const& taskId = "");

        // UXE-08 research records. Identity and authorization fields are
        // immutable once recorded; a conflicting re-save is refused rather than
        // silently overwritten. Reads are project-scoped, so a record from one
        // project is never returned for another. These methods neither run
        // research nor authorize it, and verified citations are only those the
        // caller recorded from an actual verification observation.
        void SaveResearchSession(ResearchSessionStorageRecord const& session);
        std::optional<ResearchSessionStorageRecord> GetResearchSession(std::string const& projectId,
                                                                       std::string const& sessionId);
        std::vector<ResearchSessionStorageRecord> LoadResearchSessions(std::string const& projectId);
        void SaveResearchFinding(ResearchFindingStorageRecord const& finding);
        std::optional<ResearchFindingStorageRecord> GetResearchFinding(std::string const& projectId,
                                                                       std::string const& findingId);
        std::vector<ResearchFindingStorageRecord> LoadResearchFindings(std::string const& projectId,
                                                                       std::string const& sessionId = "");

        // ------------------------------------------------------------------
        // Schema v7: Unified Council, Requirements/Decisions/WorkRequests & PlanSync
        // ------------------------------------------------------------------
        std::uint64_t AllocateCouncilPointOrdinal(std::string const& projectId);
        void SaveCouncilDecisionPoint(CouncilDecisionPointStorageRecord const& point);
        std::optional<CouncilDecisionPointStorageRecord> GetCouncilDecisionPoint(std::string const& decisionPointId);
        std::optional<CouncilDecisionPointStorageRecord> FindNonterminalCouncilDecisionPointByTriggerKey(std::string const& triggerKey);
        std::vector<CouncilDecisionPointStorageRecord> ListCouncilDecisionPoints(std::string const& projectId);
        void SaveCouncilRound(CouncilRoundStorageRecord const& round);
        std::optional<CouncilRoundStorageRecord> GetCouncilRound(std::string const& roundId);
        std::vector<CouncilRoundStorageRecord> ListCouncilRoundsForPoint(std::string const& decisionPointId);

        void SaveRequirement(RequirementStorageRecord const& record);
        std::optional<RequirementStorageRecord> GetRequirement(std::string const& requirementId);
        std::vector<RequirementStorageRecord> ListRequirements(std::string const& projectId);
        void SaveDecision(DecisionStorageRecord const& record);
        std::optional<DecisionStorageRecord> GetDecision(std::string const& decisionId);
        std::vector<DecisionStorageRecord> ListDecisions(std::string const& projectId);
        bool SetDecisionQuarantine(std::string const& decisionId, bool quarantined, std::string const& reasonEn);
        void SaveDecisionValidityAssessment(DecisionValidityStorageRecord const& assessment);
        std::vector<DecisionValidityStorageRecord> ListDecisionValidityAssessments(std::string const& decisionId);
        void SaveWorkRequest(WorkRequestStorageRecord const& record);
        std::optional<WorkRequestStorageRecord> GetWorkRequest(std::string const& workRequestId);
        std::vector<WorkRequestStorageRecord> ListWorkRequests(std::string const& projectId);
        std::optional<std::pair<std::string, std::string>> FindRequirementDecisionIdempotency(std::string const& key);
        void SaveRequirementDecisionIdempotency(std::string const& key, std::string const& payloadDigest, std::string const& resultRecordId);

        void SaveEngineeringRequest(EngineeringRequestStorageRecord const& req);
        std::optional<EngineeringRequestStorageRecord> GetEngineeringRequest(std::string const& requestId);
        std::optional<EngineeringRequestStorageRecord> FindEngineeringRequestByIdempotency(std::string const& key);
        void SaveSynchronizationBarrier(SynchronizationBarrierStorageRecord const& barrier);
        std::optional<SynchronizationBarrierStorageRecord> GetSynchronizationBarrier(std::string const& barrierId);

        // ------------------------------------------------------------------
        // Schema v8: research assignment owner record.
        //
        // Save is an upsert keyed on assignmentId that refuses to change the
        // immutable identity (project, question, approved epoch, context digest,
        // authorized scope digest and research scope) of an existing record.
        // State changes are limited to AUTHORIZED, CONSUMED, REVOKED or STALE;
        // an unknown state is refused. Reads are project-scoped for listing.
        // ------------------------------------------------------------------
        void SaveResearchAssignment(ResearchAssignmentStorageRecord const& record);
        std::optional<ResearchAssignmentStorageRecord> GetResearchAssignment(std::string const& assignmentId);
        std::vector<ResearchAssignmentStorageRecord> ListResearchAssignments(std::string const& projectId);
        bool SetResearchAssignmentState(std::string const& assignmentId, std::string const& state,
                                        std::string const& updatedAtUtc);

        ProjectClosureCheck CanCloseProject(std::string const& projectId);
        ProjectClosureOutcome CloseProject(std::string const& projectId, int expectedVersion,
                                           std::string const& operationId = "", std::string const& reason = "");
        ProjectClosureOutcome ReopenProject(std::string const& projectId, int expectedVersion,
                                            std::string const& operationId = "", std::string const& reason = "");
        std::vector<ProjectClosureRecord> LoadProjectClosures(std::string const& projectId);

        // ------------------------------------------------------------------
        // Schema v9: Project Lifecycle Phase Machine #1 (CB-11) &
        // Durable Execution Intent / Outcome Records (CB-04).
        // ------------------------------------------------------------------
        bool TransitionProjectLifecycle(std::string const& projectId,
                                        int expectedVersion,
                                        ProjectLifecyclePhase targetPhase,
                                        std::string const& reasonEn,
                                        std::string* errorEn = nullptr);
        std::optional<std::uint64_t> AdvanceApprovedEpoch(std::string const& projectId,
                                                          int expectedVersion,
                                                          std::string const& authorizationId,
                                                          std::string const& reasonEn = "",
                                                          std::string* errorEn = nullptr);

        void RecordExecutionIntent(ExecutionStorageRecord const& record);
        void MarkExecutionLaunched(std::string const& executionId,
                                   std::uint32_t processId,
                                   std::uint32_t effectiveIntegrityRid,
                                   bool isRestrictedToken,
                                   bool isAppContainer);
        void FinalizeExecutionOutcome(std::string const& executionId,
                                      std::string const& finalState,
                                      std::uint32_t exitCode,
                                      std::string const& diagnosticEn = "");
        std::optional<ExecutionStorageRecord> GetExecutionRecord(std::string const& executionId);
        std::vector<ExecutionStorageRecord> LoadExecutionRecords(std::string const& projectId,
                                                                 std::string const& taskId = "");

        // ------------------------------------------------------------------
        // B2 backup and restore boundary.
        //
        // A backup is one consistent SQLite snapshot of this store taken with
        // the online backup API from the owning connection, plus a manifest of
        // every managed byte that snapshot references. The artifacts are:
        //
        //   <destDbPath>                 the database snapshot
        //   <destDbPath>.managed/        content-addressed copies of managed bytes
        //   <destDbPath>.manifest        the reference manifest and its checksum
        //   <destDbPath>.incomplete      present only while an attempt is unfinished
        //
        // Managed classes copied: committed attachments, draft attachments and
        // diff-content blobs. Classes that are not copied are recorded in the
        // manifest with an English reason rather than silently omitted
        // (evidence workspace artifacts, reclaimable staging and separately
        // retained migration backups).
        //
        // A result is `ok` only when the snapshot passed SQLite integrity_check,
        // its schema version matched this build, every referenced managed byte
        // matched its recorded digest (SQLite's SHA-256 where one is recorded,
        // otherwise the digest observed while copying), the manifest was
        // complete against the snapshot, and a clean copy of the finished
        // snapshot opened in `verifyTempDir` reproduced the source row counts.
        // `reasonEn` is empty on success and names the exact failure otherwise;
        // a failed call never reports a verified backup.
        //
        // VerifyAndRestoreBackup re-verifies the manifest checksum, the database
        // digest and size, integrity_check, the schema version, the recorded
        // store identity, manifest completeness against the backup database and
        // every managed byte digest before touching the target. It refuses an
        // unverified or corrupt backup, a target newer than the backup, and a
        // target with a non-empty write-ahead log. Managed bytes are restored
        // first and the database is moved into place last through a temporary
        // sibling, so a failure leaves the target absent or untouched. A
        // destination that already holds different managed bytes is refused,
        // never overwritten. The restored database keeps the original absolute
        // managed-path strings recorded in its rows; bytes are restored under
        // the target store's attachments root, so an in-place restore is the
        // fully self-consistent case.
        //
        // Crash safety: an attempt writes only temporary siblings until the
        // final verified rename, and the incomplete marker lets the next call
        // re-check and remove leftovers from an interrupted one. Concurrent
        // backup/restore operations against one destination are not supported.
        // ------------------------------------------------------------------
        BackupVerificationResult CreateAndVerifyBackup(std::filesystem::path const& destDbPath,
                                                       std::filesystem::path const& verifyTempDir);
        static BackupVerificationResult VerifyAndRestoreBackup(std::filesystem::path const& backupDbPath,
                                                               std::filesystem::path const& restoreTargetPath);
        static int SchemaVersion() noexcept { return 9; }

        // ------------------------------------------------------------------
        // UXE-03 durable diff-content metadata and references.
        //
        // DiffContentStore owns the content bytes as managed blobs. These rows are
        // the SQLite authority for what a publication captured and where its
        // verified bytes live; they are not a second workspace or publication
        // authority. A reference is immutable: re-capturing the same
        // (publication, path, role) with different content is a conflict, never a
        // silent overwrite. Nothing here authorizes, publishes or reverts a
        // workspace file.
        // ------------------------------------------------------------------
        struct DiffContentBlobRecord
        {
            std::string projectId;
            std::string contentHash;   // lowercase hex SHA-256 of the plaintext
            std::string storedPath;    // managed blob (compressed and DPAPI-encrypted)
            std::uint64_t plaintextSize{0};
            std::uint64_t storedSize{0};
            std::string compression{"NONE"};
            std::string encryption{"DPAPI_USER"};
            std::string createdAtUtc;
            std::string lastVerifiedAtUtc;
        };

        struct DiffContentReferenceRecord
        {
            std::string refId;
            std::string publicationId;
            std::string projectId;
            std::string taskId;
            std::string attemptId;
            std::string cliId;         // originating CLI; empty when the controller captured
            std::string relativePath;  // canonical project-relative path
            std::string fileIdentity;  // Win32 volume serial + file index observed at capture
            std::string revision;      // revision identity recorded by the capture boundary
            std::string role;          // BASELINE or PROPOSED
            std::string contentHash;
            std::uint64_t contentSize{0};
            std::string retentionClass; // DURABLE, TEMPORARY or METADATA_ONLY
            std::string state;          // AVAILABLE, TEMPORARY, METADATA_ONLY, MISSING, ...
            std::string limitationEn;
            std::string expiresAtUtc;   // empty means no expiry
            bool protectedContent{false};
            std::string createdAtUtc;
            std::string updatedAtUtc;
        };

        struct DiffContentCaptureRecord
        {
            std::string operationId;
            std::string publicationId;
            std::string projectId;
            std::string state;    // PENDING, COMMITTED, FAILED or UNKNOWN
            std::string reasonEn;
            std::string createdAtUtc;
            std::string updatedAtUtc;
        };

        // A diff-content identity is immutable. This is thrown when an existing
        // operation or reference identity conflicts with the request, so a
        // caller can tell a deterministic refusal (a retry cannot succeed
        // unchanged) from a transient store failure (a retry can).
        struct DiffContentConflict : std::runtime_error
        {
            using std::runtime_error::runtime_error;
        };

        void SetDiffContentPolicy(std::string const& projectId, std::string const& policy);
        std::string DiffContentPolicy(std::string const& projectId);

        // Records the intent to capture one publication before any blob is written.
        // Idempotent: a second call with the same operation identity returns the
        // recorded row unchanged, so a retry cannot create a second capture.
        DiffContentCaptureRecord BeginDiffContentCapture(std::string const& operationId,
                                                          std::string const& publicationId,
                                                          std::string const& projectId);
        // Commits blobs and immutable references together. A reference identity
        // that already exists with different content refuses the whole commit.
        void CommitDiffContentCapture(std::string const& operationId,
                                      std::vector<DiffContentBlobRecord> const& blobs,
                                      std::vector<DiffContentReferenceRecord> const& references);
        void FailDiffContentCapture(std::string const& operationId, std::string const& reasonEn);
        std::optional<DiffContentCaptureRecord> GetDiffContentCapture(std::string const& operationId);

        std::optional<DiffContentBlobRecord> GetDiffContentBlob(std::string const& projectId,
                                                               std::string const& contentHash);
        std::vector<DiffContentBlobRecord> LoadDiffContentBlobs(std::string const& projectId);
        std::optional<DiffContentReferenceRecord> GetDiffContentReference(std::string const& refId);
        std::vector<DiffContentReferenceRecord> LoadDiffContentReferences(std::string const& projectId,
                                                                          std::string const& publicationId = "");
        void UpdateDiffContentReferenceState(std::string const& refId, std::string const& state,
                                             std::string const& limitationEn);
        void SetDiffContentReferenceProtection(std::string const& refId, bool protectedContent);
        void MarkDiffContentBlobVerified(std::string const& projectId, std::string const& contentHash,
                                         std::string const& atUtc);
        std::uint64_t DiffContentProjectBytes(std::string const& projectId);
        std::uint64_t DiffContentGlobalBytes();
        int DiffContentBlobReferenceCount(std::string const& projectId, std::string const& contentHash);

        struct DiffContentReclaimOutcome
        {
            std::uint64_t removedBlobs{0};
            std::uint64_t removedBytes{0};
            std::uint64_t retainedBlobs{0};
            std::uint64_t examinedBlobs{0};
            bool dryRun{false};
            bool complete{false};
            std::string reasonEn;
        };
        // Reclaims managed blobs that no protected or unexpired reference needs.
        // Deletion follows the cleanup contract: durable intent, identity-checked
        // removal, then a recorded outcome. Protected content is never eligible.
        DiffContentReclaimOutcome ReclaimDiffContent(std::string const& projectId, bool dryRun);

        std::vector<PublicationJournalStorageRecord> LoadAllPublicationJournals();


        // Testing hooks for race and concurrency verification
        void SetInspectionFileHashedHookForTesting(std::function<void()> hook) { inspectionFileHashedHook_ = std::move(hook); }
        void SetQueryActionCenterSnapshotHookForTesting(std::function<void()> hook) { queryActionCenterSnapshotHook_ = std::move(hook); }
        void SetSaveDraftAttachmentsItemHookForTesting(std::function<void(size_t index, std::string const& id)> hook) { saveDraftAttachmentsItemHook_ = std::move(hook); }
        void SetBackupHashingHookForTesting(std::function<void(std::string const& path)> hook) { backupHashingHook_ = std::move(hook); }
        void SetBackupCandidateHashingHookForTesting(std::function<void()> hook) { backupCandidateHashingHook_ = std::move(hook); }
        std::string CleanupPathKeyForTesting(std::string const& path) const { return CleanupPathKey(path); }
        std::mutex& MutexForTesting() noexcept { return mutex_; }

        // Exercises the exact production SHA-256 hex used for the Action Center
        // continuation-token integrity signature. Returns std::nullopt when the hash
        // cannot be computed. Test-only: no production path calls it.
        static std::optional<std::string> ComputeSha256HexForTesting(std::string_view input);
        // Forces the next integrity-signature computation to fail, so callers can prove
        // that a failed hash fails the query closed rather than emitting a token.
        void SetForceHashFailureForTesting(bool force) noexcept { forceHashFailureForTesting_ = force; }
        // Injects a rollback failure so callers can prove that an unconfirmed rollback is
        // reported as an UNKNOWN physical outcome and quarantines the store, instead of
        // being claimed as a definite rollback. Test-only. One shot: it fires once at the
        // next rollback owned by any transaction (SaveContribution, StageSubmission,
        // CommitSelection, the Action Center read guard) and then clears itself, so a
        // refused cleanup and a later mutation can be exercised on the same connection.
        void SetForceRollbackFailureForTesting(bool force) noexcept { forceRollbackFailureForTesting_ = force; }
        // Simulates a COMMIT that fails while the transaction is still open, so the
        // transaction-owner catch paths can be exercised at COMMIT (not only at a
        // statement or at ROLLBACK). One shot. Test-only.
        void SetForceCommitFailureForTesting(bool force) noexcept { forceCommitFailureForTesting_ = force; }
        // Simulates a seal that did not take effect on the Nth verified attachment, so the
        // partial-sealing compensation path can be executed deterministically.
        void SetSealFailureIndexForTesting(std::size_t index) noexcept { sealFailureIndexForTesting_ = index; }
        // Simulates a read-transaction COMMIT that fails while the transaction is still
        // open - the state the previous bookkeeping silently forgot.
        void SetForceActionCenterCommitFailureForTesting(bool force) noexcept { forceActionCenterCommitFailureForTesting_ = force; }
        bool IsQuarantinedForTesting() const noexcept { return poisoned_; }
        // Replaces the real managed-capacity observation (R05) so tests can force the
        // store-ceiling and free-space-reserve branches without sparse-file tricks or a
        // filled disk. The probe supplies exactly what the real observation would: every
        // Mayasaba-managed byte (database, WAL, SHM and the whole managed attachment
        // tree) and the free bytes on the store's volume. A null probe restores the real
        // observation. Test-only.
        struct CapacityObservation
        {
            std::uint64_t managedBytes{0};
            std::uint64_t freeBytes{0};
        };
        using CapacityProbe = std::function<CapacityObservation()>;
        void SetCapacityProbeForTesting(CapacityProbe probe) { capacityProbeForTesting_ = std::move(probe); }
        // Installs a capacity observation used by the NEXT constructor, so opening and
        // creation behaviour can be tested against a controlled observation instead of a
        // setter that only takes effect after the store is already open. Consumed once.
        static void SetCapacityObservationForOpenForTesting(CapacityProbe probe);

        // The Mayasaba-managed scope as it was actually observed. Completeness is tracked
        // per component because the components fail differently: the database companions
        // are cheap stats, the attachment tree is a walk that can be refused part-way, and
        // free space is a volume query. Collapsing any of them to zero would let an
        // unreadable tree look like an empty one.
        struct ManagedScopeObservation
        {
            std::uint64_t attachmentBytes{0};
            // Managed files that live beside the database rather than inside the attachment
            // tree: migration backups and their variants. A database-plus-attachments total
            // silently omits them.
            std::uint64_t otherManagedBytes{0};
            bool attachmentsComplete{false};
            bool attachmentsRootAbsent{false};
            std::uint64_t reparsePointsSkipped{0};
            std::string attachmentsReasonEn;
        };
        // Reconciles the accounted attachment total against the filesystem. The scan runs
        // WITHOUT the store mutex, so a concurrent mutation can make it stale; publication
        // is therefore guarded by an observation generation and a scan whose generation no
        // longer matches is discarded rather than published over newer accounting. This is
        // what makes it safe for owner and background callers, not just the constructor.
        void RefreshManagedScopeObservation();
        // Projected growth. A storage operation that is about to add managed bytes reserves
        // them first, so admission accounts for bytes that are not on disk yet; the
        // reservation becomes accounted bytes on success and is released on failure. Both
        // are idempotent per amount and safe to call from the owning service.
        void ReserveManagedBytes(std::uint64_t bytes);
        void CommitManagedReservation(std::uint64_t bytes);
        void ReleaseManagedReservation(std::uint64_t bytes);
        // Entries visited by the most recent managed-scope scan, and scans discarded because
        // the ledger changed underneath them. Test-only.
        std::uint64_t ManagedScopeWalkEntriesForTesting() const noexcept { return managedScopeWalkEntries_.load(); }
        std::uint64_t ManagedScopeStaleScansRejectedForTesting() const noexcept { return managedScopeStaleRejections_; }
        std::uint64_t AccountedAttachmentBytesForTesting();

        // ------------------------------------------------------------------
        // Cleanup evaluation and reclamation (R05).
        //
        // EVALUATION AND DELETION ARE SEPARATE OPERATIONS. Evaluation computes what the
        // retention policy would allow, records the result durably and deletes nothing; it
        // is safe to run on every trigger. Reclamation is a distinct, explicit call that
        // re-verifies each candidate's references immediately before removing it.
        //
        // Implemented eligibility classes here: staged copies under the managed staging
        // tree that are older than the seven-day staging grace and carry no protected
        // reference, migration backups beyond the three verified most recent, and the
        // durable unreferenced-blob scan that starts (or invalidates) the seven-day grace
        // for managed blobs; the blob owner's ReclaimDiffContent executes the removal. The
        // 30-day operational-log window has its own owner path, and optional 365-day
        // closed-project history retirement is a separate, explicit opt-in operation
        // below. Evaluation reports any class it does not cover rather than implying full
        // policy coverage.
        struct CleanupEvaluation
        {
            std::string trigger;
            bool evaluated{false};
            std::uint64_t candidates{0};
            std::uint64_t candidateBytes{0};
            // Whether every managed object was actually inspected. An evaluation that could
            // not complete must never report that nothing is eligible.
            bool complete{false};
            bool bounded{false};
            std::uint64_t examined{0};
            std::string dispositionEn;
        };
        // Runs the policy for one trigger. `trigger` is STARTUP, CHANGED_DAY,
        // EIGHTY_PERCENT or EXPLICIT. Never deletes.
        CleanupEvaluation EvaluateCleanup(std::string const& trigger);
        void ResetStagedDiscoveryCursorForTesting();
        // Removes exactly what evaluation considered eligible, bounded to 500 objects or 30
        // seconds, re-verifying references per object. Never removes protected data.
        struct CleanupReclaimResult
        {
            std::uint64_t removed{0};
            std::uint64_t retained{0};
            bool bounded{false};
            bool complete{false};
            std::string reasonEn;
        };
        CleanupReclaimResult ReclaimEligibleCleanup();

        // Which ledger component a reclaimed object belongs to. Staged attachment bytes and
        // migration backups are accounted separately, and decrementing the wrong one
        // silently corrupts both totals.
        enum class CleanupStorageClass
        {
            StagedAttachment,
            MigrationBackup
        };

        // Records that the backup owner verified a migration backup as restorable. Only
        // verified backups may be retained as part of the three the policy requires, and
        // nothing is retired while fewer than three verified backups exist.
        void RecordVerifiedBackup(std::string const& path);
        // Moves a staging copy's grace clock backwards, so the durable-scan rule can be
        // exercised without waiting seven days. Test-only.
        void BackdateStagingGraceForTesting(std::string const& path, std::uint64_t days);

        // ------------------------------------------------------------------
        // Operational log/diagnostic retention (R05, 30-day completed window).
        //
        // The registry row is the authority. A file under the managed logs tree
        // with no registry row is never eligible, however old it is: age is not
        // proof that an object is a completed log, and it is not proof that
        // nothing references it. A log becomes eligible only when it is
        // COMPLETED, its 30-day window has elapsed AND no authoritative record
        // references it (a current acceptance claim or an unresolved recovery
        // operation). Evaluation never deletes; reclamation re-verifies every
        // reference immediately before removing the exact object it identified.
        // ------------------------------------------------------------------
        enum class OperationalLogClass
        {
            OperationalLog,
            Diagnostic
        };

        struct OperationalLogRecord
        {
            std::string logId;
            std::string projectId;
            std::string storagePath;
            std::string logClass;         // OPERATIONAL_LOG | DIAGNOSTIC
            std::string state;            // OPEN | COMPLETED
            std::string createdAt;
            std::string completedAt;
            std::uint64_t recordedBytes{0};
            std::uint64_t referenceCount{0};
            std::string protectedReasonEn;
        };

        // Registers one controller-managed log file. The path must resolve inside
        // <managed root>/logs. Re-registering an identical record is idempotent; a
        // different record for the same identity or path is refused. A path this
        // store already recorded a retirement for is refused unless its bytes are
        // confirmed present: the retirement manifest is also the admission
        // tombstone, and a recorded cleanup plus an absent path means there is
        // nothing left to register against. An identity with any recorded retirement
        // is refused outright, because the manifest is that identity's permanent
        // record and a re-registered row would never become reclaimable again. The
        // owning service that writes the bytes remains responsible for admitting
        // them (ReserveManagedBytes then CommitManagedReservation), exactly like
        // every other managed-byte writer; this record does not authorize the write.
        void RegisterOperationalLog(std::string const& logId, std::string const& projectId,
            std::string const& storagePath, OperationalLogClass logClass);
        // Marks a log finished and starts its 30-day clock. Only completed logs are
        // reclaimable; an open log is retained indefinitely. The completion record is
        // never rewritten: an identical repeat is a no-op and a repeat with a different
        // recorded size is refused, so a retry cannot silently extend retention.
        void CompleteOperationalLog(std::string const& logId, std::uint64_t recordedBytes);
        // Records an authoritative dependency on the log. While at least one
        // reference exists the log is retained regardless of age.
        void ProtectOperationalLog(std::string const& logId, std::string const& ownerKind, std::string const& ownerId);
        void ReleaseOperationalLogProtection(std::string const& logId, std::string const& ownerKind, std::string const& ownerId);
        std::vector<OperationalLogRecord> OperationalLogs();

        // One durable retirement record and its observed outcome. The row is both
        // the intent committed before the irreversible step and the manifest that
        // survives it, so an interrupted retirement is reconcilable rather than
        // silently inconsistent.
        struct OperationalLogRetirement
        {
            std::string logId;
            std::string storagePath;
            std::string state;      // PENDING | DELETED | ABSENT | RETAINED | REPLACED | FAILED | UNCERTAIN
            bool bytesPresent{false};
            bool resolved{false};
            std::string reasonEn;
        };
        // Read-only view of the durable retirement manifest.
        std::vector<OperationalLogRetirement> OperationalLogRetirementManifest();
        // Reconciles retirement intents left unresolved by an earlier process. It
        // never deletes: it observes, records ABSENT/RETAINED/REPLACED/UNCERTAIN, and
        // leaves any unobservable outcome unresolved. Called automatically when an
        // existing store is opened; an explicit call is a re-check.
        std::vector<OperationalLogRetirement> RecoverOperationalLogRetirements();
        // Moves a completed log's clock backwards so the 30-day window can be
        // exercised without waiting. Test-only.
        void BackdateOperationalLogCompletionForTesting(std::string const& logId, std::uint64_t days);
        // Runs after a retirement intent is committed and before the verified
        // removal, so a test can interrupt or substitute in exactly that window.
        void SetOperationalLogRemovalPhaseHookForTesting(std::function<void()> hook) { operationalLogRemovalPhaseHook_ = std::move(hook); }
        // Moves an unreferenced managed blob's grace clock backwards. The clock begins
        // only when a durable scan records the blob as verified unreferenced, so a test
        // starts it with a scan and then moves it backwards. Test-only.
        void BackdateUnreferencedBlobGraceForTesting(std::string const& projectId,
            std::string const& contentHash, std::uint64_t days);
        // The recorded durable start of one blob's unreferenced grace, if any. Test-only.
        std::optional<std::string> UnreferencedBlobGraceStartForTesting(std::string const& projectId,
            std::string const& contentHash);
        // Durable unreferenced-scan records written so far. Test-only, for the bound.
        std::uint64_t CleanupScanCount();
        // Advances the retention clock's observed day count without rewriting the
        // durable closure or opt-in records. Test-only: the clock itself is always
        // derived from those authoritative timestamps.
        void BackdateHistoryClockForTesting(std::uint64_t days);

        // ------------------------------------------------------------------
        // Optional closed-project history retention (365 days).
        //
        // Preservation is the default and history expires only under an explicit
        // per-project opt-in. The clock starts at the later of the durable closure
        // commit and the opt-in commit. Warnings at 30 and 7 days are recorded durably
        // before eligibility. Retirement is a separate explicit operation that writes
        // a durable manifest (with per-class boundary anchors) before deleting
        // anything, rechecks protection per batch, and records a checkpoint.
        // ------------------------------------------------------------------
        // One enum, owned by the pure policy in RetentionPolicy.h, so the projection
        // and the decision table cannot drift apart.
        using HistoryWarningStage = retention::HistoryWarningStage;
        struct ProjectHistoryRetentionStatus
        {
            bool projectFound{false};
            bool optedIn{false};
            bool projectClosed{false};
            bool retired{false};
            std::string policyVersion;
            std::string optInAtUtc;
            // max(latest durable closure commit, opt-in commit); empty when unknown.
            std::string clockStartUtc;
            std::string eligibleAtUtc;
            std::uint32_t daysOnClock{0};
            std::uint32_t daysRemaining{0};
            HistoryWarningStage warning{HistoryWarningStage::None};
            // Warnings that are due now and not yet recorded durably.
            std::vector<std::string> warningsDueEn;
            bool eligible{false};
            bool protectedDependencies{false};
            std::string dispositionEn;
        };
        // Records or withdraws the explicit per-project opt-in. Withdrawal before a
        // retirement commit prevents future retirement; it cannot restore records that
        // were already lawfully retired.
        ProjectHistoryRetentionStatus SetProjectHistoryRetentionOptIn(std::string const& projectId,
            std::string const& policyVersion, bool optIn);
        // Read-only projection. Never records a warning or changes a clock.
        ProjectHistoryRetentionStatus ProjectHistoryRetention(std::string const& projectId);

        struct HistoryRetirementManifest
        {
            std::string manifestId;
            std::string projectId;
            std::string policyVersion;
            std::string clockStartUtc;
            std::string cutoffAtUtc;
            std::string state; // PENDING | PLANNED | RETIRING | COMPLETE | BLOCKED | SUPERSEDED
            std::string entriesJson;
            std::string entriesDigest;
            std::string checkpointJson;
            std::string reasonEn;
            std::uint64_t plannedRows{0};
            std::uint64_t retiredRows{0};
            std::vector<std::string> classes;
        };
        // Records any due warnings and builds (but does not execute) a manifest of the
        // rows a retirement would remove. Returns BLOCKED with the reason when an
        // opt-in, clock or protection condition prevents retirement.
        HistoryRetirementManifest PlanProjectHistoryRetirement(std::string const& projectId);
        // Executes at most one bounded batch of a recorded manifest (500 rows), in
        // separate transactions: the manifest is durable before the irreversible
        // deletes, each batch rechecks protection, and the checkpoint records what
        // was retired. dryRun records nothing. The recorded per-project opt-in is the
        // user's explicit authorization for this retention; the application boundary
        // that calls this still owns Policy Engine validation and UI disclosure.
        HistoryRetirementManifest RetireProjectHistory(std::string const& projectId, bool dryRun);
        std::optional<HistoryRetirementManifest> LoadHistoryRetirementManifest(std::string const& projectId);

        // Effective local-storage ceiling. The contract sets a 10 GiB default with a
        // user-settable 2-100 GiB range. The value is persisted so it survives restart, and
        // it only moves the threshold: lowering it never discards protected records, it just
        // makes admission refuse sooner.
        static constexpr std::uint64_t kDefaultCeilingGiB = 10;
        static constexpr std::uint64_t kMinCeilingGiB = 2;
        static constexpr std::uint64_t kMaxCeilingGiB = 100;
        void SetStorageCeilingGiB(std::uint64_t gib);
        std::uint64_t StorageCeilingGiB();

        // The scheduled cleanup entry point: runs the changed-day and 80%-capacity triggers,
        // each of which is self-gating, then prunes the evaluation log. It is called when a
        // store is opened and by the application's periodic maintenance timer, so an
        // in-session threshold crossing is noticed without waiting for the next open.
        // What one scheduled-maintenance pass did. The triggers are self-gating, so a
        // trigger that correctly declines is a successful invocation: "invoked" records that
        // the scheduler called it, "evaluated" records that the trigger's own rule let it run.
        struct MaintenanceResult
        {
            bool changedDayInvoked{false};
            bool eightyPercentInvoked{false};
            bool changedDayEvaluated{false};
            bool eightyPercentEvaluated{false};
            std::string changedDayDispositionEn;
            std::string eightyPercentDispositionEn;
            std::uint64_t evaluationsPruned{0};
            std::optional<CleanupReclaimResult> reclaim;
        };
        MaintenanceResult RunScheduledMaintenance();
        // Rows currently held in the evaluation log. Test-only, for the pruning bound.
        std::uint64_t CleanupEvaluationCount();
        // Overrides the accounted managed-byte ledger so the 80% capacity trigger can be
        // exercised without writing 1.6 GiB of real data. Test-only.
        void SetManagedLedgerForTesting(std::uint64_t attachmentBytes, std::uint64_t otherManagedBytes);
        void SetForcePathCanonicalizationFailureForTesting(bool force) noexcept { forcePathCanonicalizationFailureForTesting_ = force; }
        void SetForcePathCanonicalizationFailureForTestingPath(std::string const& p) { forcedPathCanonicalFailurePath_ = p; }
        void ClearForcePathCanonicalizationFailureForTestingPath() { forcedPathCanonicalFailurePath_.clear(); }
        // Makes one staged path unobservable, so the difference between "the bytes are
        // absent" and "the bytes could not be observed" can be exercised deterministically
        // instead of by trying to provoke a real ACL or I/O failure. Test-only.
        void SetForceStagedPresenceFailureForTestingPath(std::string const& p) { forcedStagedPresenceFailurePath_ = p; }
        void ClearForceStagedPresenceFailureForTestingPath() { forcedStagedPresenceFailurePath_.clear(); }
        // Runs after the draft-clear retirement commit and before its deletion phase. That
        // is the window in which an object could be replaced between the identity that
        // justified eligibility and the identity used for removal, so a test can attempt a
        // substitution there rather than only inside the deleter. Test-only.
        void SetClearDeletionPhaseHookForTesting(std::function<void()> hook) { clearDeletionPhaseHook_ = std::move(hook); }
        // Runs after a reclamation intent has been committed and before the verified removal,
        // so a test can attempt a substitution in exactly the window the identity check
        // exists to cover. Test-only.
        void SetReclaimRemovalPhaseHookForTesting(std::function<void()> hook) { reclaimRemovalPhaseHook_ = std::move(hook); }

        // Safe bounded cancellation for maintenance / reclamation passes.
        using CancellationProbe = std::function<bool()>;
        void SetMaintenanceCancellation(CancellationProbe probe) { maintenanceCancellation_ = std::move(probe); }

    private:
        sqlite3* db_{nullptr};
        std::filesystem::path file_;
        std::mutex mutex_;
        std::atomic_uint64_t requestedDraftRevision_{0};
        uint64_t savedDraftRevision_{0};
        std::function<void()> inspectionFileHashedHook_;
        std::function<void()> queryActionCenterSnapshotHook_;
        std::function<void(size_t index, std::string const& id)> saveDraftAttachmentsItemHook_;
        CapacityProbe capacityProbeForTesting_;
        // Ledger override for the 80% trigger. Absent (managedLedgerOverrideForTesting_ false)
        // the gate reads the real accounted bytes.
        bool managedLedgerOverrideForTesting_{false};
        std::uint64_t managedLedgerAttachmentForTesting_{0};
        std::uint64_t managedLedgerOtherForTesting_{0};
        // Accounted Mayasaba-managed bytes. `attachmentBytes_` is maintained incrementally
        // by the operations that add and remove managed attachment bytes, and reconciled by
        // a scan; `reservedBytes_` is growth that has been admitted but is not on disk yet.
        // Both are guarded by mutex_ so write admission reads a consistent snapshot.
        std::uint64_t attachmentBytes_{0};
        std::uint64_t otherManagedBytes_{0};
        std::uint64_t reservedBytes_{0};
        bool managedScopeObserved_{false};
        bool managedScopeComplete_{false};
        std::string managedScopeReasonEn_;
        // Bumped by every ledger mutation, so a scan that started earlier can be rejected.
        std::uint64_t managedScopeGeneration_{0};
        std::atomic<std::uint64_t> managedScopeStaleRejections_{0};
        // Written only by a scan, but two concurrent scans would race on it, so it is
        // atomic and each scan publishes its own local count at the end.
        mutable std::atomic<std::uint64_t> managedScopeWalkEntries_{0};
        // Scans the filesystem without holding mutex_. Caller publishes the result.
        ManagedScopeObservation ScanManagedScope() const;
        // Applies a confirmed removal to the accounted total. Caller holds mutex_.
        void AccountManagedRemoval_locked(std::uint64_t bytes, CleanupStorageClass storageClass);
        // Deletes a managed file only after proving it is still the object whose eligibility
        // was established: the handle is opened first, its identity compared, and the removal
        // performed on that same handle. Caller holds mutex_.
        bool RemoveVerifiedManagedFile_locked(std::string const& path,
            StagedObjectIdentity const& expected, std::string* reasonEn);
        // One reclaimable object considered by cleanup evaluation.
        struct CleanupCandidate
        {
            std::string path;
            std::string projectId;
            std::uint64_t bytes{0};
            CleanupStorageClass storageClass{CleanupStorageClass::StagedAttachment};
            // Identity captured when this object became eligible; the removal phase compares
            // against it so an object swapped in after eligibility is not the one deleted.
            StagedObjectIdentity identity;
        };
        // Collects eligible objects under mutex_, bounded to the contract's batch size.
        // Result of one discovery pass. Completeness is a first-class field: a partial scan
        // that looks like an empty one is how a policy reports "nothing to reclaim" while
        // unread data still occupies the disk.
        // A durable start of the unreferenced-blob grace. It is written only after a
        // scan actually verified the blob unreferenced, never inferred from file age.
        struct BlobGraceStart
        {
            std::string pathKey;
            std::string projectId;
            std::string contentHash;
            StagedObjectIdentity identity;
        };
        struct CleanupCollection
        {
            std::vector<CleanupCandidate> candidates;
            std::vector<std::string> unregisteredGracePaths;
            std::vector<std::string> referencedPathsToInvalidateGrace;
            std::vector<BlobGraceStart> blobGraceStarts;
            std::vector<std::string> blobPathsToInvalidateGrace;
            // Verified-backup manifest rows whose file is confirmed gone. The record
            // no longer describes a retained backup, so it is retired in the same
            // transactional write as the other observations rather than being
            // re-probed as an error on every later pass.
            std::vector<std::string> staleBackupManifestPaths;
            std::uint64_t blobScanExamined{0};
            std::uint64_t blobScanUnreferenced{0};
            bool blobScanComplete{true};
            std::string blobScanReasonEn;
            bool complete{false};
            bool bounded{false};
            std::uint64_t examined{0};
            std::string firstErrorEn;
        };
        CleanupCollection CollectCleanupCandidates_locked(std::unique_lock<std::mutex>& lock, std::chrono::steady_clock::time_point deadline);
        // Applies one collection's durable observations: invalidates grace for objects
        // that became referenced, starts grace for newly observed unreferenced objects,
        // and records the scan run. Caller holds mutex_ and a write transaction.
        void ApplyCleanupObservations_locked(CleanupCollection const& collection);
        void RecordCleanupEvaluation_locked(CleanupEvaluation const& evaluation);
        std::uint64_t EffectiveCeilingBytes_locked();
        std::uint64_t PruneCleanupEvaluations_locked();
        bool LastCleanupEvaluationDay_locked(std::string* day);

        // ---- Operational log/diagnostic retention internals ----
        // The managed directory that registered logs must resolve inside.
        std::filesystem::path OperationalLogRoot() const { return ManagedAttachmentRoot() / "logs"; }
        bool IsInsideOperationalLogRoot_locked(std::string const& path, std::string* reasonEn) const;
        // Counts every authoritative reference to the log (explicit owner rows plus
        // any protected attachment/draft record naming the path). INT_MAX means the
        // count could not be established, which is treated as protected.
        int CountOperationalLogReferences_locked(std::string const& logId, std::string const& storagePath);
        std::string LatestOperationalLogRetirementState_locked(std::string const& logId);
        // Upserts the one durable intent/outcome row for a log. Nonterminal states
        // leave resolved_at empty.
        void RecordOperationalLogRetirement_locked(std::string const& logId, std::string const& projectId,
            std::string const& storagePath, std::string const& state, StagedObjectIdentity const& identity,
            std::uint64_t bytes, std::string const& reason);
        struct OperationalLogEvaluation
        {
            std::uint64_t candidates{0};
            std::uint64_t candidateBytes{0};
            std::uint64_t examined{0};
            bool bounded{false};
            bool complete{true};
            std::string firstErrorEn;
        };
        // One bounded, read-only eligibility pass. Never deletes.
        OperationalLogEvaluation EvaluateOperationalLogs_locked(std::chrono::steady_clock::time_point deadline);
        // One bounded retirement pass: durable intent, verified removal, durable outcome.
        void ReclaimOperationalLogs_locked(std::chrono::steady_clock::time_point deadline, CleanupReclaimResult& result);

        std::string lastStagedDiscoveryCursor_;
        // Keyset cursor for the unreferenced-blob pass, so it makes forward progress
        // across bounded passes instead of restarting at the first row forever.
        std::string lastBlobScanCursorProject_;
        std::string lastBlobScanCursorHash_;
        bool forcePathCanonicalizationFailureForTesting_{false};
        std::string forcedPathCanonicalFailurePath_;
        std::string forcedStagedPresenceFailurePath_;
        std::function<void()> clearDeletionPhaseHook_;
        std::function<void(std::string const& path)> backupHashingHook_;
        std::function<void()> backupCandidateHashingHook_;
        // Test-only day offset for the retention clock. It changes only the observed
        // elapsed days; the durable clock start is still read from the closure and
        // opt-in records, and no production path sets it.
        std::uint64_t historyClockBackdateForTesting_{0};
        std::function<void()> reclaimRemovalPhaseHook_;
        std::function<void()> operationalLogRemovalPhaseHook_;
        // True only while the constructor runs its idempotent schema DDL, migration and the
        // two bounded recovery passes (crash-operation reconciliation and interrupted-cleanup
        // recovery): these writes are part of opening, and opening an existing store must
        // never be capacity-gated, so the capacity check - only the capacity check; the
        // quarantine check still applies - is suppressed for exactly this span. Every
        // post-open mutation is capacity-gated as before.
        //
        // The span is deliberately not wider than that, and the distinction it encodes is:
        //   - inspection (reads)            never gated, at any time;
        //   - creating a brand-new store    gated, as ordinary write admission;
        //   - opening an existing store     never gated, so it stays inspectable and
        //                                   recoverable at the ceiling or on a low volume;
        //   - schema DDL and migration      exempt, because a migration that stops half-way
        //                                   leaves a worse state than an over-ceiling store,
        //                                   and it is bounded and pre-backed-up;
        //   - bounded recovery              exempt, for the same reason: it exists to restore
        //                                   consistency and must not be blocked by the
        //                                   condition it is meant to describe;
        //   - ordinary writes               gated, always.
        // No ordinary mutation may run while this is true; it is cleared immediately after
        // the recovery calls, before the constructor returns.
        bool openSchemaPhase_{false};
        bool inSettingsAdmission_{false};
        CancellationProbe maintenanceCancellation_;
        bool forceHashFailureForTesting_{false};
        bool forceRollbackFailureForTesting_{false};
        bool forceCommitFailureForTesting_{false};
        std::size_t sealFailureIndexForTesting_{ static_cast<std::size_t>(-1) };
        bool forceActionCenterCommitFailureForTesting_{false};
        // Set when a transaction could not be returned to a known state. While set, write
        // operations fail closed with an explicit reason instead of issuing SQL on a
        // connection whose transaction state is UNKNOWN. Only reopening the store clears it.
        bool poisoned_{false};
#ifdef _WIN32
        HANDLE instanceMutex_{nullptr};
        HANDLE identityHandle_{INVALID_HANDLE_VALUE};
        HANDLE legacyMutex_{nullptr};
#endif
        void Exec(char const* sql);
        CapacityObservation ObserveCapacity_locked();
        void CheckWriteCapacity(WriteAdmissionScope scope = WriteAdmissionScope::Ordinary);

        // Mandatory admission for every mutation: a quarantined connection records nothing.
        void AdmitWrite_locked(WriteAdmissionScope scope = WriteAdmissionScope::Ordinary);
        void BeginRecoveryTransaction_locked();
        // Refuses an attachment identity that another project already owns, checked inside
        // the same transaction as the write it guards.
        void RefuseForeignAttachmentIdentity_locked(std::string const& projectId, std::string const& attachmentId);
        // Number of protected references other than (projectId, attachmentId) that still
        // point at the same recorded staged path: draft rows of any project and committed
        // attachment rows. Must be called inside the same write transaction that
        // established eligibility.
        int CountOtherProtectedReferences_locked(std::string const& stagedPath, std::string const& projectId, std::string const& attachmentId);
        // Lowercase canonical spelling used as the journal key, so a cleanup tombstone
        // matches an admission spelled through a case variant or dot segments. Falls back
        // to the lowercase raw spelling when the path cannot be canonicalized: an
        // uncanonicalizable path must still be tombstoned, not silently admitted.
        std::string CleanupPathKey(std::string const& path) const;
        // Three outcomes, never two. A filesystem observation can fail - an inaccessible
        // parent, a conversion failure, an I/O error - and a failure is not absence.
        // Collapsing it to "not present" is how a recovery pass ends up certifying that
        // bytes were removed when nothing was observed at all.
        enum class StagedPresence
        {
            Absent,
            Present,
            Unknown
        };
        StagedPresence ObserveStagedPresence(std::string const& path, std::string* reasonEn) const;
        // Current journal state for (project, path), if a row exists. Caller holds mutex_.
        bool JournalState_locked(std::string const& projectId, std::string const& stagedPath, std::string* state) const;
        // Volume serial and file index of the object currently at `path`, captured inside
        // the eligibility section. `valid` is false when no regular object could be
        // opened, which makes every later identity comparison fail closed.
        StagedObjectIdentity CaptureStagedObjectIdentity(std::string const& path) const;
        std::uint64_t CaptureStagedFileSize(std::string const& path) const;
        void RecordCleanupIntent_locked(std::string const& projectId, std::string const& stagedPath, std::string const& state, std::string const& reason);
        void ResolveCleanupIntent_locked(std::string const& projectId, std::string const& stagedPath, std::string const& state, std::string const& reason);
        // Records the observed outcome of a cleanup whose physical effect has already
        // happened. Caller holds mutex_; it opens its own transaction because the
        // retirement transaction has committed by then. A resolution that cannot be
        // recorded leaves the intent PENDING on purpose - the next open reconciles it
        // from the observed physical state - and does not turn a completed cleanup into
        // a reported failure.
        void ResolveCleanup(std::string const& projectId, std::string const& stagedPath, std::string const& state, std::string const& reason);
        // Refuses a READY admission that names a path this store has durably recorded as
        // cleaned and whose bytes are still absent. This is what stops an admission that
        // resumes after a deletion from claiming a valid READY reference to bytes that no
        // longer exist. It is deliberately narrow: a path is refused only when this store
        // cleaned it AND the bytes are still gone, so re-staging the same path and
        // admitting it is allowed, and no pre-existing record is affected.
        void RefuseCleanedPathAdmission_locked(std::string const& status, std::string const& stagedPath);
        // A PENDING diff-content capture at open belongs to a process that no longer
        // exists. It is marked UNKNOWN (never COMMITTED) so a retry with the same
        // operation identity can complete it; content-addressed blobs already written
        // are reused, and an uncompressed leftover is reclaimable after its grace.
        void RecoverDiffContentCaptures();
        // Attaches the recorded source citations to `findings` from one ordered,
        // project-scoped query. Caller holds mutex_. Sources whose finding is not
        // in `findings` are ignored, never synthesized into a finding.
        void AttachResearchSources_locked(std::vector<ResearchFindingStorageRecord>& findings,
                                          std::string const& projectId);
        int PathReferenceMatch(std::string const& a, std::string const& b, bool forceFailure = false) const;
        // Establishes the transaction state after a failed mutation; quarantines the store
        // when the rollback cannot be proven.
        void RollbackAfterFailure_locked() noexcept;
        // Backstop: denies writes on a quarantined connection at the SQLite layer, so no
        // call path can bypass admission.
        static int WriteAdmissionAuthorizer(void* userData, int action, char const* arg1, char const* arg2,
                                            char const* databaseName, char const* triggerName);
        // Refuses a draft-attachment write that would change the attachment manifest a
        // locked pending submission was admitted with. The pending row is the authority
        // here, not the interface's projection of it: a caller that never went through the
        // Chat composer is stopped at the same boundary.
        //
        // Allowed while a submission is pending: status degradation of a READY row (a
        // truthful invalidation, which is what recovery and reconciliation produce),
        // error-message updates, writes to rows that are already not READY, and no-op
        // rewrites. Refused: new attachment identities, READY-ward transitions, and any
        // change to the size, digest or staged path of a READY row.
        void RefusePendingManifestMutation_locked(
            std::string const& projectId,
            std::string const& attachmentId,
            std::string const& newStatus,
            std::string const& newSha256,
            std::uint64_t newSize,
            std::string const& newPath);
        // Refuses deleting a draft row that a locked pending submission's manifest covers.
        void RefusePendingManifestDeletion_locked(std::string const& projectId, std::string const& attachmentId);
        ProjectClosureCheck CanCloseProject_locked(std::string const& projectId);
        // Recomputes the retention clock from the durable closure and opt-in records.
        // Caller holds mutex_.
        ProjectHistoryRetentionStatus ProjectHistoryRetention_locked(std::string const& projectId);
        // Shared owner path for CloseProject and ReopenProject. Caller holds
        // mutex_. Admission precedes every statement; one BEGIN IMMEDIATE
        // transaction records the closure row and the project update together,
        // so a refusal writes nothing and a committed change is never partial.
        ProjectClosureOutcome ChangeProjectClosure_locked(std::string const& projectId, int expectedVersion,
                                                          bool close, std::string const& operationId,
                                                          std::string const& reason);
        static void Bind(sqlite3_stmt* statement, int index, std::string const& value);
        static std::string Text(sqlite3_stmt* statement, int column);
        static void Check(int status, sqlite3* database);
    };
}
