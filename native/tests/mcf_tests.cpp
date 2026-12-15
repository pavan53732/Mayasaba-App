// Native tests for the MCF-v2 extended Storage API: durable outbox, retry,
// acknowledgement, dead-letter, replay, inbox admission and sequence allocation.
//
// Every test asserts a specific postcondition of its own store; none shares state
// with another. The build is the same source link list as storage_tests.

#include "../Mayasaba/Storage.h"
#include "../Mayasaba/DeliveryContract.h"
#include "../Mayasaba/Sha256Hex.h"

#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>

namespace fs = std::filesystem;
using mayasaba::Storage;
using namespace mayasaba;
namespace delivery = mayasaba::delivery;

#define EXPECT(cond) \
    do { \
        if (!(cond)) { \
            throw std::runtime_error(std::string("Assertion failed: ") + #cond + " at " + __FILE__ + ":" + std::to_string(__LINE__)); \
        } \
    } while (0)

namespace
{
    // A deterministic, canonical UUIDv4-shaped identity. Version and variant
    // nibbles are set so the contract's shape check is exercised, not bypassed.
    std::string Uuid(char const* seed)
    {
        unsigned long long h = 1469598103934665603ull;
        for (char const* p = seed; *p; ++p) { h ^= static_cast<unsigned char>(*p); h *= 1099511628211ull; }
        char buffer[37];
        unsigned long long const a = h;
        unsigned long long const b = h * 6364136223846793005ull + 1442695040888963407ull;
        std::snprintf(buffer, sizeof buffer, "%08llx-%04llx-4%03llx-a%03llx-%012llx",
                      a & 0xFFFFFFFFull,
                      (a >> 32) & 0xFFFFull,
                      (a >> 48) & 0x0FFFull,
                      (b >> 8) & 0x0FFFull,
                      b & 0xFFFFFFFFFFFFull);
        return std::string(buffer);
    }

    delivery::OutboxEnvelope MakeEnvelope(char const* seed, std::uint64_t sequence,
                                          std::string const& projectId,
                                          std::string const& orderingScope,
                                          std::string messageClass = "TASK_CONTROL")
    {
        std::string const base(seed);
        delivery::OutboxEnvelope envelope;
        envelope.envelopeId = Uuid(base.c_str());
        envelope.messageClass = messageClass;
        envelope.sender = "controller";
        envelope.recipients = { "hermes-agent" };
        envelope.projectId = projectId;
        envelope.approvedEpoch = "1";
        envelope.operationId = Uuid((base + ".operation").c_str());
        envelope.effectId = Uuid((base + ".effect").c_str());
        envelope.orderingScope = orderingScope;
        envelope.sequence = sequence;
        envelope.correlationId = Uuid((base + ".correlation").c_str());
        envelope.payloadType = "task.control.v1";
        // Canonical by construction: one key, no whitespace.
        envelope.payload = "{\"a\":1}";
        auto const digest = mayasaba::Sha256Hex(envelope.payload);
        if (!digest.has_value()) throw std::runtime_error("sha256 unavailable");
        envelope.payloadDigest = *digest;
        envelope.createdAtUtc = "2026-12-09T09:00:00.000Z";
        return envelope;
    }

    delivery::CommandReceipt Enqueue(Storage& store, delivery::OutboxEnvelope const& envelope,
                                     std::string const& operationId,
                                     std::string const& requestBytes = "",
                                     std::string const& ackState = "QUEUED",
                                     std::string const& contextDigest = "context-1",
                                     std::string const& recordedAt = "2026-12-09T09:00:00.000Z")
    {
        mayasaba::CommandCommit command;
        // A receipt's operation identity must be a canonical UUID (the registry
        // pattern); the readable seed is hashed into one so the test stays
        // legible and the product's own validation is exercised, not bypassed.
        command.operationId = Uuid(operationId.c_str());
        command.commandId = Uuid((operationId + ".command").c_str());
        command.canonicalRequestBytes = requestBytes.empty()
            ? "{\"operation\":\"" + operationId + "\"}"
            : requestBytes;
        command.owner = "mcf-v2";
        command.recordedAtUtc = recordedAt;
        // A COMMITTED receipt requires at least one event identity.
        command.eventIds = { Uuid((operationId + ".event").c_str()) };

        McfOutboxRecord record;
        record.envelope = envelope;
        record.sessionId = "session-1";
        record.contributionId = "contribution-1";
        record.contextDigest = contextDigest;
        record.ackState = ackState;
        record.updatedAtUtc = recordedAt;
        return store.EnqueueMcfEnvelope(command, record);
    }

    McfOutboxRecord Incoming(delivery::OutboxEnvelope const& envelope,
                                      std::string const& session = "session-1",
                                      std::string const& contribution = "contribution-1",
                                      std::string const& context = "context-1")
    {
        McfOutboxRecord record;
        record.envelope = envelope;
        record.sessionId = session;
        record.contributionId = contribution;
        record.contextDigest = context;
        return record;
    }

    McfInboundExpectation Expectation(std::string const& projectId,
                                               std::string const& epoch = "1")
    {
        McfInboundExpectation expected;
        expected.projectId = projectId;
        expected.approvedEpoch = epoch;
        return expected;
    }

    // Dead-letters one envelope so replay has something to act on.
    void DeadLetter(Storage& store, std::string const& envelopeId, std::string const& at)
    {
        EXPECT(store.BeginMcfOutboxAttempt(envelopeId, at));
        EXPECT(store.RecordMcfOutboxFailure(envelopeId, "FAILED", "terminal failure", "", 1, at));
        EXPECT(!store.LoadMcfDeadLetters(store.LoadMcfOutboxEnvelope(envelopeId)->envelope.projectId).empty());
    }

    void RawExec(fs::path const& path, std::string const& sql)
    {
        sqlite3* db = nullptr;
        std::wstring const wide = path.wstring();
        if (sqlite3_open16(wide.c_str(), &db) != SQLITE_OK)
            throw std::runtime_error("raw open failed");
        char* error = nullptr;
        int const rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error);
        std::string message = error ? error : std::string{};
        if (error) sqlite3_free(error);
        sqlite3_close(db);
        if (rc != SQLITE_OK) throw std::runtime_error("raw exec failed: " + message);
    }

    int RawScalar(fs::path const& path, std::string const& sql)
    {
        sqlite3* db = nullptr;
        std::wstring const wide = path.wstring();
        if (sqlite3_open16(wide.c_str(), &db) != SQLITE_OK)
            throw std::runtime_error("raw open failed");
        sqlite3_stmt* statement = nullptr;
        int value = -1;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &statement, nullptr) == SQLITE_OK)
        {
            if (sqlite3_step(statement) == SQLITE_ROW) value = sqlite3_column_int(statement, 0);
            sqlite3_finalize(statement);
        }
        sqlite3_close(db);
        return value;
    }

    // ------------------------------------------------------------------
    // Enqueue and receipt atomicity
    // ------------------------------------------------------------------

    void TestEnqueuePersistsOutboxAndReceipt(fs::path const& root)
    {
        Storage store(root / "enqueue.db");
        std::string const project = Uuid("enqueue.project");
        std::string const scope = "project:" + project;
        auto const envelope = MakeEnvelope("enqueue.env", 1, project, scope);

        auto const receipt = Enqueue(store, envelope, "enqueue.op");
        EXPECT(receipt.resultKind == delivery::ResultKind::Committed);
        EXPECT(receipt.resultRecordId == envelope.envelopeId);
        EXPECT(receipt.resultRecordVersion == "1");

        auto const loaded = store.LoadMcfOutboxEnvelope(envelope.envelopeId);
        EXPECT(loaded.has_value());
        EXPECT(loaded->envelope.payload == envelope.payload);
        EXPECT(loaded->envelope.recipients.size() == 1);
        EXPECT(loaded->sessionId == "session-1");
        EXPECT(loaded->contributionId == "contribution-1");
        EXPECT(loaded->contextDigest == "context-1");
        EXPECT(loaded->ackState == "QUEUED");
        EXPECT(loaded->retryCount == 0);
        EXPECT(!store.LoadMcfOutboxEnvelope(Uuid("enqueue.missing")).has_value());

        auto const storedReceipt = store.ReceiptForOperation(Uuid("enqueue.op"));
        EXPECT(storedReceipt.has_value());
        EXPECT(storedReceipt->resultKind == delivery::ResultKind::Committed);
    }

    void TestEnqueueIdempotency(fs::path const& root)
    {
        Storage store(root / "enqueue-idempotency.db");
        std::string const project = Uuid("idem.project");
        std::string const scope = "project:" + project;
        auto const envelope = MakeEnvelope("idem.env", 1, project, scope);

        auto const first = Enqueue(store, envelope, "idem.op");
        EXPECT(first.resultKind == delivery::ResultKind::Committed);

        // Same identity, same canonical bytes: a DUPLICATE that writes no second row.
        auto const duplicate = Enqueue(store, envelope, "idem.op");
        EXPECT(duplicate.resultKind == delivery::ResultKind::Duplicate);
        EXPECT(duplicate.originalReceiptId == first.receiptId);
        EXPECT(duplicate.originalReceiptDigest.size() == 64);
        EXPECT(store.LoadDueMcfOutbox(project, "2026-12-09T09:00:00.000Z").size() == 1);

        // Same identity, different bytes: refused, and the original is untouched.
        auto const conflict = Enqueue(store, envelope, "idem.op",
                                      "{\"operation\":\"idem.op\",\"changed\":true}");
        EXPECT(conflict.resultKind == delivery::ResultKind::Refused);
        EXPECT(conflict.errorCode == "IDEMPOTENCY_CONFLICT");
        EXPECT(store.LoadDueMcfOutbox(project, "2026-12-09T09:00:00.000Z").size() == 1);
        auto const original = store.ReceiptForOperation(Uuid("idem.op"));
        EXPECT(original->receiptId == first.receiptId);
        EXPECT(original->resultKind == delivery::ResultKind::Committed);
    }

    void TestEnqueueCommitFailureLeavesNoRows(fs::path const& root)
    {
        Storage store(root / "enqueue-failure.db");
        std::string const project = Uuid("fail.project");
        std::string const scope = "project:" + project;
        auto const envelope = MakeEnvelope("fail.env", 1, project, scope);

        store.SetForceCommitFailureForTesting(true);
        bool threw = false;
        try { Enqueue(store, envelope, "fail.op"); }
        catch (std::exception const&) { threw = true; }
        EXPECT(threw);
        // Atomicity: neither half of the pair survives a failed commit.
        EXPECT(!store.LoadMcfOutboxEnvelope(envelope.envelopeId).has_value());
        EXPECT(!store.ReceiptForOperation(Uuid("fail.op")).has_value());
        EXPECT(!store.IsQuarantinedForTesting());

        // The failed rollback did not wedge the connection.
        auto const recovered = Enqueue(store, MakeEnvelope("fail.env2", 2, project, scope), "fail.op2");
        EXPECT(recovered.resultKind == delivery::ResultKind::Committed);
    }

    // ------------------------------------------------------------------
    // Inbox admission
    // ------------------------------------------------------------------

    void TestInboxDuplicateAdmission(fs::path const& root)
    {
        Storage store(root / "inbox-duplicate.db");
        std::string const project = Uuid("dup.project");
        std::string const scope = "project:" + project;
        auto const incoming = Incoming(MakeEnvelope("dup.env", 1, project, scope));
        auto const expected = Expectation(project);

        auto const first = store.AdmitMcfInboxEnvelope(incoming, expected, "2026-12-09T09:00:00.000Z");
        EXPECT(first.admitted);
        EXPECT(!first.duplicate);
        EXPECT(!first.heldForGap);
        EXPECT(first.receipt.has_value());
        EXPECT(first.receipt->payloadDigest == incoming.envelope.payloadDigest);
        EXPECT(first.receipt->ackState == "RECEIVED");

        auto const second = store.AdmitMcfInboxEnvelope(incoming, expected, "2026-12-09T09:01:00.000Z");
        EXPECT(!second.admitted);
        EXPECT(second.duplicate);
        EXPECT(second.receipt.has_value());
        EXPECT(second.receipt->receiptId == first.receipt->receiptId);

        auto const stored = store.LoadMcfInboxReceipt(incoming.envelope.envelopeId);
        EXPECT(stored.has_value());
        EXPECT(stored->receiptId == first.receipt->receiptId);
    }

    void TestInboxConflictingIdentity(fs::path const& root)
    {
        Storage store(root / "inbox-conflict.db");
        std::string const project = Uuid("conflict.project");
        std::string const scope = "project:" + project;
        auto const original = Incoming(MakeEnvelope("conflict.env", 1, project, scope));
        auto const expected = Expectation(project);

        auto const first = store.AdmitMcfInboxEnvelope(original, expected, "2026-12-09T09:00:00.000Z");
        EXPECT(first.admitted);

        // Same stable identity, different document. The original must be unchanged.
        auto conflicting = original;
        conflicting.envelope.sequence = 2;
        conflicting.envelope.payload = "{\"a\":2}";
        conflicting.envelope.payloadDigest = *mayasaba::Sha256Hex(conflicting.envelope.payload);

        auto const refused = store.AdmitMcfInboxEnvelope(conflicting, expected, "2026-12-09T09:01:00.000Z");
        EXPECT(!refused.admitted);
        EXPECT(refused.conflict);
        EXPECT(refused.rejectionCode == "IDEMPOTENCY_CONFLICT");

        auto const stored = store.LoadMcfInboxReceipt(original.envelope.envelopeId);
        EXPECT(stored.has_value());
        EXPECT(stored->payloadDigest == original.envelope.payloadDigest);

        // The refused attempt occupied no sequence: a different envelope at
        // sequence 2 is delivered normally.
        auto const successor = Incoming(MakeEnvelope("conflict.env2", 2, project, scope));
        auto const delivered = store.AdmitMcfInboxEnvelope(successor, expected, "2026-12-09T09:02:00.000Z");
        EXPECT(delivered.admitted);
    }

    void TestInboxGapHoldThenRelease(fs::path const& root)
    {
        Storage store(root / "inbox-gap.db");
        std::string const project = Uuid("gap.project");
        std::string const scope = "project:" + project;
        auto const expected = Expectation(project);

        auto const later = Incoming(MakeEnvelope("gap.env2", 2, project, scope));
        auto const held = store.AdmitMcfInboxEnvelope(later, expected, "2026-12-09T09:00:00.000Z");
        EXPECT(!held.admitted);
        EXPECT(held.heldForGap);
        EXPECT(!held.receipt.has_value());
        EXPECT(!store.LoadMcfInboxReceipt(later.envelope.envelopeId).has_value());

        // A redelivery of the held envelope is still held, not admitted.
        auto const heldAgain = store.AdmitMcfInboxEnvelope(later, expected, "2026-12-09T09:00:30.000Z");
        EXPECT(heldAgain.duplicate);
        EXPECT(heldAgain.heldForGap);
        EXPECT(!heldAgain.receipt.has_value());

        // The missing predecessor releases it in order.
        auto const first = Incoming(MakeEnvelope("gap.env1", 1, project, scope));
        auto const admitted = store.AdmitMcfInboxEnvelope(first, expected, "2026-12-09T09:01:00.000Z");
        EXPECT(admitted.admitted);
        EXPECT(store.LoadMcfInboxReceipt(first.envelope.envelopeId).has_value());
        EXPECT(store.LoadMcfInboxReceipt(later.envelope.envelopeId).has_value());

        auto const third = Incoming(MakeEnvelope("gap.env3", 3, project, scope));
        EXPECT(store.AdmitMcfInboxEnvelope(third, expected, "2026-12-09T09:02:00.000Z").admitted);
    }

    void TestInboxScopeAndIdentityChecks(fs::path const& root)
    {
        Storage store(root / "inbox-scope.db");
        std::string const project = Uuid("scope.project");
        std::string const other = Uuid("scope.other");
        std::string const scope = "project:" + project;

        auto const crossProject = Incoming(MakeEnvelope("scope.env", 1, other, "project:" + other));
        auto const cross = store.AdmitMcfInboxEnvelope(crossProject, Expectation(project), "2026-12-09T09:00:00.000Z");
        EXPECT(!cross.admitted);
        EXPECT(cross.rejectionCode == "CROSS_PROJECT");
        EXPECT(!store.LoadMcfInboxReceipt(crossProject.envelope.envelopeId).has_value());

        auto const wrongEpoch = Incoming(MakeEnvelope("scope.env2", 1, project, scope));
        auto const epoch = store.AdmitMcfInboxEnvelope(wrongEpoch, Expectation(project, "2"), "2026-12-09T09:00:00.000Z");
        EXPECT(!epoch.admitted);
        EXPECT(epoch.rejectionCode == "EPOCH_MISMATCH");

        auto expected = Expectation(project);
        expected.requireSessionMatch = true;
        expected.sessionId = "session-expected";
        auto const wrongSession = Incoming(MakeEnvelope("scope.env3", 1, project, scope), "session-actual");
        auto const session = store.AdmitMcfInboxEnvelope(wrongSession, expected, "2026-12-09T09:00:00.000Z");
        EXPECT(!session.admitted);
        EXPECT(session.rejectionCode == "SESSION_MISMATCH");

        // Malformed traffic is refused with the contract's own code.
        auto malformed = Incoming(MakeEnvelope("scope.env4", 1, project, scope));
        malformed.envelope.payload = "{\"a\":9}"; // digest no longer matches
        auto const malformedResult = store.AdmitMcfInboxEnvelope(malformed, Expectation(project), "2026-12-09T09:00:00.000Z");
        EXPECT(!malformedResult.admitted);
        EXPECT(malformedResult.rejectionCode == "INTEGRITY_FAILURE");
        EXPECT(!malformedResult.reasonEn.empty());
    }

    // ------------------------------------------------------------------
    // Retry, acknowledgement, dead letter
    // ------------------------------------------------------------------

    void TestAcknowledgeRemovesFromQueue(fs::path const& root)
    {
        Storage store(root / "ack.db");
        std::string const project = Uuid("ack.project");
        std::string const scope = "project:" + project;
        auto const envelope = MakeEnvelope("ack.env", 1, project, scope);
        Enqueue(store, envelope, "ack.op");

        EXPECT(store.BeginMcfOutboxAttempt(envelope.envelopeId, "2026-12-09T09:00:00.000Z"));
        EXPECT(store.LoadMcfOutboxEnvelope(envelope.envelopeId)->ackState == "SENDING");
        EXPECT(store.AcknowledgeMcfOutboxEnvelope(envelope.envelopeId, "2026-12-09T09:00:01.000Z"));
        // A second acknowledgement is not a second delivery.
        EXPECT(!store.AcknowledgeMcfOutboxEnvelope(envelope.envelopeId, "2026-12-09T09:00:02.000Z"));
        auto const record = store.LoadMcfOutboxEnvelope(envelope.envelopeId);
        EXPECT(record->ackState == "ACKNOWLEDGED");
        EXPECT(store.LoadDueMcfOutbox(project, "2026-12-09T23:59:59.000Z").empty());
        auto const attempts = store.LoadMcfOutboxAttempts(envelope.envelopeId);
        EXPECT(attempts.size() == 1);
        EXPECT(attempts[0].outcome == "ACKNOWLEDGED");
    }

    void TestRetryBackoffThenDeadLetter(fs::path const& root)
    {
        Storage store(root / "retry.db");
        std::string const project = Uuid("retry.project");
        std::string const scope = "project:" + project;
        auto const envelope = MakeEnvelope("retry.env", 1, project, scope);
        Enqueue(store, envelope, "retry.op");

        std::string const t0 = "2026-12-09T09:00:00.000Z";
        std::string const retryAt = "2026-12-09T09:05:00.000Z";
        EXPECT(store.BeginMcfOutboxAttempt(envelope.envelopeId, t0));
        EXPECT(store.RecordMcfOutboxFailure(envelope.envelopeId, "TIMEOUT", "no response", retryAt, 2, t0));

        auto record = store.LoadMcfOutboxEnvelope(envelope.envelopeId);
        EXPECT(record->ackState == "RETRY_WAIT");
        EXPECT(record->retryCount == 1);
        EXPECT(record->nextRetryAtUtc == retryAt);
        EXPECT(record->lastError == "no response");

        // Not due before the retry time, due at it.
        EXPECT(store.LoadDueMcfOutbox(project, "2026-12-09T09:04:59.000Z").empty());
        EXPECT(store.LoadDueMcfOutbox(project, retryAt).size() == 1);

        std::string const t1 = "2026-12-09T09:05:00.000Z";
        EXPECT(store.BeginMcfOutboxAttempt(envelope.envelopeId, t1));
        EXPECT(store.RecordMcfOutboxFailure(envelope.envelopeId, "TIMEOUT", "no response", "", 2, t1));

        record = store.LoadMcfOutboxEnvelope(envelope.envelopeId);
        EXPECT(record->ackState == "DEAD_LETTERED");
        EXPECT(record->retryCount == 2);
        EXPECT(store.LoadDueMcfOutbox(project, "2026-12-09T23:59:59.000Z").empty());

        auto const dead = store.LoadMcfDeadLetters(project);
        EXPECT(dead.size() == 1);
        EXPECT(dead[0].envelopeId == envelope.envelopeId);
        EXPECT(dead[0].retryCount == 2);
        EXPECT(dead[0].reason.find("TIMEOUT") != std::string::npos);
        EXPECT(dead[0].replayedEnvelopeId.empty());

        auto const attempts = store.LoadMcfOutboxAttempts(envelope.envelopeId);
        EXPECT(attempts.size() == 2);
        EXPECT(attempts[0].outcome == "TIMEOUT");
        EXPECT(attempts[1].outcome == "TIMEOUT");

        // A terminal envelope accepts no further attempt or failure.
        EXPECT(!store.BeginMcfOutboxAttempt(envelope.envelopeId, "2026-12-09T09:06:00.000Z"));
        EXPECT(!store.RecordMcfOutboxFailure(envelope.envelopeId, "FAILED", "late", "", 2, "2026-12-09T09:06:00.000Z"));
    }

    void TestExpireDisposableOnly(fs::path const& root)
    {
        Storage store(root / "expire.db");
        std::string const project = Uuid("expire.project");
        std::string const scope = "project:" + project;

        auto const heartbeat = MakeEnvelope("expire.heartbeat", 1, project, scope, "HEARTBEAT_DISPOSABLE");
        Enqueue(store, heartbeat, "expire.op1");
        EXPECT(store.ExpireDisposableMcfEnvelope(heartbeat.envelopeId, "2026-12-09T09:00:00.000Z"));
        EXPECT(store.LoadMcfOutboxEnvelope(heartbeat.envelopeId)->ackState == "EXPIRED_DISPOSABLE");
        // Terminal: a second expiry changes nothing.
        EXPECT(!store.ExpireDisposableMcfEnvelope(heartbeat.envelopeId, "2026-12-09T09:00:01.000Z"));

        // A control message is never expired by this call.
        auto const control = MakeEnvelope("expire.control", 2, project, scope);
        Enqueue(store, control, "expire.op2");
        EXPECT(!store.ExpireDisposableMcfEnvelope(control.envelopeId, "2026-12-09T09:00:00.000Z"));
        EXPECT(store.LoadMcfOutboxEnvelope(control.envelopeId)->ackState == "QUEUED");
        EXPECT(store.LoadDueMcfOutbox(project, "2026-12-09T09:00:00.000Z").size() == 1);
    }

    // ------------------------------------------------------------------
    // Replay
    // ------------------------------------------------------------------

    void TestReplayLinksAndRequiresApprovedEpoch(fs::path const& root)
    {
        Storage store(root / "replay.db");
        std::string const project = Uuid("replay.project");
        std::string const scope = "project:" + project;

        auto envelope = MakeEnvelope("replay.env", 1, project, scope);
        envelope.approvedEpoch = "3";
        Enqueue(store, envelope, "replay.op");
        DeadLetter(store, envelope.envelopeId, "2026-12-09T09:00:00.000Z");

        // The epoch must match the dead letter's, and the new identity must be a UUID.
        EXPECT(!store.ReplayDeadLetterMcfEnvelope(envelope.envelopeId, Uuid("replay.new1"), "4",
                                                  "2026-12-09T09:10:00.000Z").has_value());
        EXPECT(!store.ReplayDeadLetterMcfEnvelope(envelope.envelopeId, "not-a-uuid", "3",
                                                  "2026-12-09T09:10:00.000Z").has_value());

        // When the project record exists, the supplied epoch is checked against it.
        store.BindProject(project, "Replay", "C:/Replay");
        EXPECT(!store.ReplayDeadLetterMcfEnvelope(envelope.envelopeId, Uuid("replay.new1"), "3",
                                                  "2026-12-09T09:10:00.000Z").has_value());
        store.SetProjectApprovedEpoch(project, 3);

        auto const replay = store.ReplayDeadLetterMcfEnvelope(envelope.envelopeId, Uuid("replay.new1"), "3",
                                                              "2026-12-09T09:10:00.000Z");
        EXPECT(replay.has_value());
        EXPECT(replay->envelope.envelopeId == Uuid("replay.new1"));
        EXPECT(replay->envelope.originalEnvelopeId == envelope.envelopeId);
        EXPECT(replay->envelope.sequence > envelope.sequence);
        EXPECT(replay->envelope.approvedEpoch == "3");
        EXPECT(replay->ackState == "QUEUED");
        EXPECT(replay->retryCount == 0);
        EXPECT(replay->envelope.payload == envelope.payload);

        // The dead letter records its successor, and a second replay cannot fork it.
        auto dead = store.LoadMcfDeadLetters(project);
        EXPECT(dead.size() == 1);
        EXPECT(dead[0].replayedEnvelopeId == Uuid("replay.new1"));
        EXPECT(!store.ReplayDeadLetterMcfEnvelope(envelope.envelopeId, Uuid("replay.new2"), "3",
                                                  "2026-12-09T09:11:00.000Z").has_value());

        // The replayed envelope is a real queued row.
        EXPECT(store.LoadMcfOutboxEnvelope(Uuid("replay.new1")).has_value());
        EXPECT(store.LoadDueMcfOutbox(project, "2026-12-09T09:11:00.000Z").size() == 1);
    }

    // ------------------------------------------------------------------
    // Supersede and sequence allocation
    // ------------------------------------------------------------------

    void TestSupersedeMarksWithoutDeleting(fs::path const& root)
    {
        Storage store(root / "supersede.db");
        std::string const project = Uuid("supersede.project");
        std::string const scope = "project:" + project;
        auto const first = MakeEnvelope("supersede.env1", 1, project, scope);
        auto const second = MakeEnvelope("supersede.env2", 2, project, scope);
        Enqueue(store, first, "supersede.op1");
        Enqueue(store, second, "supersede.op2");

        // Due rows are ordered by scope then sequence, and the limit is honored.
        auto const due = store.LoadDueMcfOutbox(project, "2026-12-09T09:00:00.000Z");
        EXPECT(due.size() == 2);
        EXPECT(due[0].envelope.sequence == 1);
        EXPECT(due[1].envelope.sequence == 2);
        EXPECT(store.LoadDueMcfOutbox(project, "2026-12-09T09:00:00.000Z", 1).size() == 1);

        EXPECT(store.SupersedeMcfEnvelopes(project, "plan superseded") == 2);
        // Never deleted: the rows and their payloads remain.
        auto const a = store.LoadMcfOutboxEnvelope(first.envelopeId);
        auto const b = store.LoadMcfOutboxEnvelope(second.envelopeId);
        EXPECT(a.has_value() && b.has_value());
        EXPECT(a->superseded && b->superseded);
        EXPECT(a->lastError == "plan superseded");
        EXPECT(a->envelope.payload == first.payload);
        EXPECT(store.LoadDueMcfOutbox(project, "2026-12-09T23:59:59.000Z").empty());
        EXPECT(store.SupersedeMcfEnvelopes(project, "again") == 0);

        // Selective supersession by context digest.
        auto const third = MakeEnvelope("supersede.env3", 3, project, scope);
        Enqueue(store, third, "supersede.op3", "", "QUEUED", "context-2");
        EXPECT(store.SupersedeMcfEnvelopes(project, "other context", std::nullopt,
                                           std::optional<std::string>("context-1")) == 0);
        EXPECT(store.SupersedeMcfEnvelopes(project, "matching context", std::nullopt,
                                           std::optional<std::string>("context-2")) == 1);
    }

    void TestSequenceMonotonicPerScope(fs::path const& root)
    {
        Storage store(root / "sequence.db");
        std::string const project = Uuid("sequence.project");
        std::string const scope = "project:" + project;

        EXPECT(store.NextMcfOutboxSequence(scope) == 1);
        EXPECT(store.NextMcfOutboxSequence(scope) == 2);
        // A different scope has its own counter.
        EXPECT(store.NextMcfOutboxSequence("project:" + Uuid("sequence.other")) == 1);

        // An explicitly sequenced envelope advances the allocation past it.
        Enqueue(store, MakeEnvelope("sequence.env", 10, project, scope), "sequence.op");
        EXPECT(store.NextMcfOutboxSequence(scope) == 11);

        // Concurrent callers all receive distinct, strictly increasing values.
        std::mutex guard;
        std::vector<std::uint64_t> allocated;
        std::vector<std::thread> workers;
        for (int i = 0; i < 8; ++i)
        {
            workers.emplace_back([&]
            {
                auto const value = store.NextMcfOutboxSequence(scope);
                std::lock_guard lock(guard);
                allocated.push_back(value);
            });
        }
        for (auto& worker : workers) worker.join();

        EXPECT(allocated.size() == 8);
        std::set<std::uint64_t> const unique(allocated.begin(), allocated.end());
        EXPECT(unique.size() == 8);
        EXPECT(*unique.begin() == 12);
        EXPECT(*unique.rbegin() == 19);
    }

    // ------------------------------------------------------------------
    // Quarantine
    // ------------------------------------------------------------------

    void TestQuarantineRefusesMcfMutations(fs::path const& root)
    {
        fs::path const path = root / "quarantine.db";
        std::string const project = Uuid("quarantine.project");
        std::string const scope = "project:" + project;
        auto const envelope = MakeEnvelope("quarantine.env", 1, project, scope);

        auto refusal = [](std::function<void()> const& action) -> std::string
        {
            try { action(); }
            catch (std::exception const& error) { return error.what(); }
            return {};
        };

        {
            Storage store(path);
            Enqueue(store, envelope, "quarantine.op");

            // A COMMIT that fails and a rollback that cannot be proven leave the
            // connection inside an unknown transaction, which must quarantine.
            store.SetForceCommitFailureForTesting(true);
            store.SetForceRollbackFailureForTesting(true);
            bool threw = false;
            try { store.BeginMcfOutboxAttempt(envelope.envelopeId, "2026-12-09T09:00:00.000Z"); }
            catch (std::exception const&) { threw = true; }
            EXPECT(threw);
            EXPECT(store.IsQuarantinedForTesting());

            // Every MCF mutation fails closed with the quarantine explanation.
            EXPECT(refusal([&] { store.NextMcfOutboxSequence(scope); }).find("quarantined") != std::string::npos);
            EXPECT(refusal([&] { store.SupersedeMcfEnvelopes(project, "x"); }).find("quarantined") != std::string::npos);
            EXPECT(refusal([&] { store.AcknowledgeMcfOutboxEnvelope(envelope.envelopeId, "2026-12-09T09:00:00.000Z"); }).find("quarantined") != std::string::npos);
            EXPECT(refusal([&] { store.LoadDueMcfOutbox(project, "2026-12-09T09:00:00.000Z"); }).empty()); // reads still work
            EXPECT(refusal([&] {
                auto const incoming = Incoming(MakeEnvelope("quarantine.inbox", 1, project, scope));
                store.AdmitMcfInboxEnvelope(incoming, Expectation(project), "2026-12-09T09:00:00.000Z");
            }).find("quarantined") != std::string::npos);
        }
        {
            // Reopening is the authorized recovery: the unknown transaction died
            // with the connection.
            Storage reopened(path);
            EXPECT(!reopened.IsQuarantinedForTesting());
            EXPECT(reopened.NextMcfOutboxSequence(scope) >= 1);
        }
    }

    // ------------------------------------------------------------------
    // Additive schema tables on an existing store
    // ------------------------------------------------------------------

    void TestAdditiveTablesRecreatedForExistingStore(fs::path const& root)
    {
        fs::path const path = root / "migration.db";
        std::string const project = Uuid("migration.project");
        std::string const scope = "project:" + project;

        {
            Storage store(path);
            Enqueue(store, MakeEnvelope("migration.env", 1, project, scope), "migration.op");
            EXPECT(store.NextMcfOutboxSequence(scope) == 2);
        }

        // Simulate a store written before these additive tables existed. The
        // always-run schema block is what recreates them on open.
        RawExec(path, "DROP TABLE mcf_ordering_sequences; DROP TABLE mcf_inbox_rejections;");

        {
            Storage store(path);
            // Allocation derives from the surviving outbox maximum rather than
            // restarting at zero and colliding with sequence 1.
            EXPECT(store.NextMcfOutboxSequence(scope) == 2);

            auto const incoming = Incoming(MakeEnvelope("migration.rejected", 1,
                                                         Uuid("migration.other"),
                                                         "project:" + Uuid("migration.other")));
            auto const result = store.AdmitMcfInboxEnvelope(incoming, Expectation(project),
                                                            "2026-12-09T09:00:00.000Z");
            EXPECT(!result.admitted);
            EXPECT(result.rejectionCode == "CROSS_PROJECT");
        }

        EXPECT(RawScalar(path, "SELECT count(*) FROM mcf_ordering_sequences;") == 1);
        EXPECT(RawScalar(path, "SELECT count(*) FROM mcf_inbox_rejections;") == 1);
        // The schema version is unchanged by these additive tables: they are
        // created by every open, so no migration step or version bump is
        // introduced. Compare with the owner's constant, never a literal, so a
        // deliberate schema bump does not fail this test for the wrong reason.
        EXPECT(RawScalar(path, "PRAGMA user_version;") == Storage::SchemaVersion());
    }
}

int main()
{
    fs::path const root = fs::temp_directory_path() / ("mayasaba_mcf_tests_" + Uuid("root"));
    fs::create_directories(root);

    struct Case { char const* name; void (*run)(fs::path const&); };
    Case const cases[] = {
        { "enqueue persists outbox and receipt", TestEnqueuePersistsOutboxAndReceipt },
        { "enqueue idempotency: duplicate and conflict", TestEnqueueIdempotency },
        { "enqueue commit failure leaves no rows", TestEnqueueCommitFailureLeavesNoRows },
        { "inbox duplicate admission", TestInboxDuplicateAdmission },
        { "inbox conflicting identity", TestInboxConflictingIdentity },
        { "inbox gap hold then release", TestInboxGapHoldThenRelease },
        { "inbox scope and identity checks", TestInboxScopeAndIdentityChecks },
        { "acknowledge removes from queue", TestAcknowledgeRemovesFromQueue },
        { "retry backoff then dead letter", TestRetryBackoffThenDeadLetter },
        { "expire disposable only", TestExpireDisposableOnly },
        { "replay links and requires approved epoch", TestReplayLinksAndRequiresApprovedEpoch },
        { "supersede marks without deleting", TestSupersedeMarksWithoutDeleting },
        { "sequence monotonic per scope", TestSequenceMonotonicPerScope },
        { "quarantine refuses MCF mutations", TestQuarantineRefusesMcfMutations },
        { "additive tables recreated for existing store", TestAdditiveTablesRecreatedForExistingStore },
    };

    int failures = 0;
    for (auto const& test : cases)
    {
        try
        {
            test.run(root);
            std::cout << "PASS " << test.name << std::endl;
        }
        catch (std::exception const& error)
        {
            ++failures;
            std::cout << "FAIL " << test.name << ": " << error.what() << std::endl;
        }
    }

    fs::remove_all(root);
    std::cout << (failures == 0 ? "PASS: " : "FAIL: ") << (sizeof cases / sizeof cases[0]) - failures
              << " of " << (sizeof cases / sizeof cases[0]) << " MCF test cases passed" << std::endl;
    return failures == 0 ? 0 : 1;
}
