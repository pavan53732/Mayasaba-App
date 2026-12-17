// Native tests for the MCF-v2 extended Storage API and its product-level
// driving paths: durable outbox, retry, acknowledgement, dead-letter, explicit
// replay, disposable expiry, supersession, inbox admission and sequence
// allocation.
//
// Every test asserts a specific postcondition of its own store; none shares state
// with another. The build is the same source link list as storage_tests, plus the
// header-only dispatcher.

#include "../Mayasaba/Storage.h"
#include "../Mayasaba/DeliveryContract.h"
#include "../Mayasaba/McfDispatcher.h"
#include "../Mayasaba/Sha256Hex.h"

#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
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
namespace mcf = mayasaba::mcf;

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

    // A recipient is one item, but the durable encoding joins recipients with
    // '\n'. Without a control-character refusal, "a\nb" is written as one
    // recipient and read back as two, so identity and duplicate checking see
    // different items than were stored.
    void TestEnvelopeRecipientsRefuseControlCharacters(fs::path const& root)
    {
        std::string const project = Uuid("recipient.control.project");
        auto envelope = MakeEnvelope("recipient.control.env", 1, project, "project:" + project);

        envelope.recipients = { std::string("hermes\nkilo") };
        EXPECT(delivery::Validate(envelope) == delivery::EnvelopeError::RecipientControlCharacter);
        for (char const control : { '\t', '\r', '\0', '\x1f', '\x7f' })
        {
            envelope.recipients = { std::string("agent") + control };
            EXPECT(delivery::Validate(envelope) == delivery::EnvelopeError::RecipientControlCharacter);
        }

        // Non-control text remains accepted, including multi-byte UTF-8 whose
        // bytes are all >= 0x80 (the C0 check must not mistake them).
        envelope.recipients = { "hermes-agent", std::string("agent") + "\xC3\xA9" };
        EXPECT(delivery::Validate(envelope) == delivery::EnvelopeError::None);

        // The refusal is on the write path, not only in the pure validator: a
        // control-bearing recipient is never persisted, and an ordinary
        // multi-recipient envelope still round-trips as exactly two items.
        Storage store(root / "recipient-control.db");
        auto const refused = MakeEnvelope("recipient.control.bad", 1, project, "project:" + project);
        auto bad = refused;
        bad.recipients = { std::string("hermes\nkilo") };
        bool threw = false;
        try { Enqueue(store, bad, "recipient.control.bad.op"); }
        catch (std::exception const&) { threw = true; }
        EXPECT(threw);
        EXPECT(store.QueuedOutbox(project).empty());

        auto const good = MakeEnvelope("recipient.control.good", 2, project, "project:" + project);
        auto withTwo = good;
        withTwo.recipients = { "hermes-agent", "kilo-code" };
        Enqueue(store, withTwo, "recipient.control.good.op");
        auto const stored = store.LoadMcfOutboxEnvelope(withTwo.envelopeId);
        EXPECT(stored.has_value());
        EXPECT(stored->envelope.recipients.size() == 2);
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
        EXPECT(store.ExpireDisposableMcfEnvelope(heartbeat.envelopeId, "2026-12-09T09:05:00.000Z",
                                                "2026-12-09T09:00:00.000Z"));
        EXPECT(store.LoadMcfOutboxEnvelope(heartbeat.envelopeId)->ackState == "EXPIRED_DISPOSABLE");
        // Terminal: a second expiry changes nothing.
        EXPECT(!store.ExpireDisposableMcfEnvelope(heartbeat.envelopeId, "2026-12-09T09:05:01.000Z",
                                                  "2026-12-09T09:00:01.000Z"));

        // A control message is never expired by this call.
        auto const control = MakeEnvelope("expire.control", 2, project, scope);
        Enqueue(store, control, "expire.op2");
        EXPECT(!store.ExpireDisposableMcfEnvelope(control.envelopeId, "2026-12-09T09:05:00.000Z",
                                                  "2026-12-09T09:00:00.000Z"));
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
                                                  "test-authorization",
                                                  "2026-12-09T09:10:00.000Z").has_value());
        EXPECT(!store.ReplayDeadLetterMcfEnvelope(envelope.envelopeId, "not-a-uuid", "3",
                                                  "test-authorization",
                                                  "2026-12-09T09:10:00.000Z").has_value());
        // An anonymous replay is refused: nothing would be auditable afterwards.
        EXPECT(!store.ReplayDeadLetterMcfEnvelope(envelope.envelopeId, Uuid("replay.new1"), "3", "",
                                                  "2026-12-09T09:10:00.000Z").has_value());

        // When the project record exists, the supplied epoch is checked against it.
        store.BindProject(project, "Replay", "C:/Replay");
        EXPECT(!store.ReplayDeadLetterMcfEnvelope(envelope.envelopeId, Uuid("replay.new1"), "3",
                                                  "test-authorization",
                                                  "2026-12-09T09:10:00.000Z").has_value());
        store.SetProjectApprovedEpoch(project, 3);

        auto const replay = store.ReplayDeadLetterMcfEnvelope(envelope.envelopeId, Uuid("replay.new1"), "3",
                                                              "test-authorization",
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
        EXPECT(dead[0].replayAuthorizationRef == "test-authorization");
        EXPECT(!store.ReplayDeadLetterMcfEnvelope(envelope.envelopeId, Uuid("replay.new2"), "3",
                                                  "test-authorization",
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

    // ------------------------------------------------------------------
    // Product-level driving paths: explicit replay, disposable expiry,
    // supersession. Storage APIs alone do not establish that the product
    // invokes them within the registered C09 bounds.
    // ------------------------------------------------------------------

    void TestDispatcherRegisteredBounds(fs::path const& root)
    {
        (void)root;
        // The driver's defaults are the registered C06 D9 / C09 B5 bounds, not
        // arbitrary numbers that could drift from the contract.
        mcf::DispatcherPolicy const policy;
        EXPECT(policy.maxAttempts == 4); // initial attempt plus three redeliveries
        EXPECT(policy.backoffMs[0] == std::chrono::milliseconds(2000));
        EXPECT(policy.backoffMs[1] == std::chrono::milliseconds(5000));
        EXPECT(policy.backoffMs[2] == std::chrono::milliseconds(15000));
        EXPECT(policy.receiptBound == std::chrono::milliseconds(15000));
        EXPECT(mcf::kDisposableHeartbeatExpiry == std::chrono::minutes(5));
    }

    void TestDispatcherReplayIsExplicitLinkedAndDurable(fs::path const& root)
    {
        fs::path const path = root / "dispatcher-replay.db";
        std::string const project = Uuid("dispatcher.replay.project");
        std::string const other = Uuid("dispatcher.replay.other");
        std::string const scope = "project:" + project;
        std::string const newId = Uuid("dispatcher.replay.new");
        {
            Storage store(path);
            mcf::McfDispatcher dispatcher(store);

            auto envelope = MakeEnvelope("dispatcher.replay.env", 1, project, scope);
            envelope.approvedEpoch = "3";
            Enqueue(store, envelope, "dispatcher.replay.op");
            DeadLetter(store, envelope.envelopeId, "2026-12-09T09:00:00.000Z");

            mcf::ReplayRequest request;
            request.projectId = project;
            request.currentApprovedEpoch = "3";
            request.deadLetterEnvelopeId = envelope.envelopeId;
            request.newEnvelopeId = newId;
            request.authorizationRef = "recovery-action-1";

            // Replay is never automatic: without an explicit authorization
            // reference it is refused and nothing is created.
            auto unauthorized = request;
            unauthorized.authorizationRef.clear();
            auto const refused = dispatcher.Replay(unauthorized);
            EXPECT(!refused.replayed);
            EXPECT(refused.errorEn.find("authorization") != std::string::npos);
            EXPECT(!store.LoadMcfOutboxEnvelope(newId).has_value());

            // Another project's authority cannot reach this dead letter by id.
            auto crossProject = request;
            crossProject.projectId = other;
            auto const cross = dispatcher.Replay(crossProject);
            EXPECT(!cross.replayed);
            EXPECT(cross.errorEn.find("this project") != std::string::npos);

            // A stale epoch is refused before the store is asked.
            auto stale = request;
            stale.currentApprovedEpoch = "4";
            auto const staleOut = dispatcher.Replay(stale);
            EXPECT(!staleOut.replayed);
            EXPECT(staleOut.errorEn.find("stale") != std::string::npos);

            auto const replayed = dispatcher.Replay(request);
            EXPECT(replayed.replayed);
            EXPECT(replayed.envelopeId == newId);

            auto const successor = store.LoadMcfOutboxEnvelope(newId);
            EXPECT(successor.has_value());
            // The new envelope is linked to the original delivery/effect
            // identity; replay is delivery, not a new material operation.
            EXPECT(successor->envelope.originalEnvelopeId == envelope.envelopeId);
            EXPECT(successor->envelope.effectId == envelope.effectId);
            EXPECT(successor->envelope.operationId == envelope.operationId);
            EXPECT(successor->envelope.payload == envelope.payload);
            EXPECT(successor->envelope.approvedEpoch == "3");
            EXPECT(successor->envelope.sequence > envelope.sequence);
            EXPECT(successor->ackState == "QUEUED");
            EXPECT(successor->retryCount == 0);

            // Explicit: it queues, it does not deliver, and no reply exists.
            EXPECT(!store.LoadMcfInboxReceipt(successor->envelope.envelopeId).has_value());

            // A second replay would fork delivery into two successors.
            auto const forked = dispatcher.Replay(request);
            EXPECT(!forked.replayed);
        }
        {
            // Restart recovery: the dead letter's successor link, the
            // authorization that produced it and the queued successor are all
            // durable.
            Storage reopened(path);
            auto const dead = reopened.LoadMcfDeadLetters(project);
            EXPECT(dead.size() == 1);
            EXPECT(dead[0].replayedEnvelopeId == newId);
            EXPECT(dead[0].replayAuthorizationRef == "recovery-action-1");
            auto const successor = reopened.LoadMcfOutboxEnvelope(newId);
            EXPECT(successor.has_value());
            EXPECT(successor->ackState == "QUEUED");
            EXPECT(reopened.LoadDueMcfOutbox(project, "2026-12-09T09:10:00.000Z").size() == 1);
        }
    }

    void TestDispatcherDeliversReplaySuccessor(fs::path const& root)
    {
        Storage store(root / "dispatcher-replay-delivery.db");
        std::string const project = Uuid("dispatcher.deliver.project");
        std::string const scope = "project:" + project;
        mcf::McfDispatcher dispatcher(store);

        auto envelope = MakeEnvelope("dispatcher.deliver.env", 1, project, scope);
        Enqueue(store, envelope, "dispatcher.deliver.op");
        DeadLetter(store, envelope.envelopeId, "2026-12-09T09:00:00.000Z");

        // Enqueued before the replay: the replay successor takes the next
        // sequence in the ordering scope, so an explicit later sequence would
        // collide with it.
        auto const fresh = MakeEnvelope("dispatcher.deliver.fresh", 2, project, scope);
        Enqueue(store, fresh, "dispatcher.deliver.fresh.op");

        mcf::ReplayRequest request;
        request.projectId = project;
        request.currentApprovedEpoch = "1";
        request.deadLetterEnvelopeId = envelope.envelopeId;
        request.authorizationRef = "recovery-action-2";
        auto const replayed = dispatcher.Replay(request);
        EXPECT(replayed.replayed);

        // Only a replay successor may use the replay delivery path; a fresh
        // queued envelope belongs to the ordinary dispatch path.
        auto const wrongTarget = dispatcher.DeliverReplay(fresh.envelopeId,
            [](McfOutboxRecord const&) { mcf::DeliveryAttempt a; a.ok = true; return a; });
        EXPECT(!wrongTarget.delivered);
        EXPECT(wrongTarget.errorEn.find("replay successor") != std::string::npos);

        int invocations = 0;
        bool sawLinked = false;
        bool sawDurableSending = false;
        auto const out = dispatcher.DeliverReplay(replayed.envelopeId,
            [&](McfOutboxRecord const& outbound) -> mcf::DeliveryAttempt
            {
                ++invocations;
                // Observe only: an assertion thrown here would be caught by the
                // dispatcher as a transport error and misreported.
                sawLinked = outbound.envelope.originalEnvelopeId == envelope.envelopeId;
                auto const durable = store.LoadMcfOutboxEnvelope(outbound.envelope.envelopeId);
                sawDurableSending = durable.has_value() && durable->ackState == "SENDING";
                mcf::DeliveryAttempt attempt;
                attempt.ok = true;
                attempt.responseText = "A replayed English reply.";
                return attempt;
            });
        EXPECT(invocations == 1);
        EXPECT(sawLinked);
        EXPECT(sawDurableSending);
        EXPECT(out.delivered);
        EXPECT(out.responseText == "A replayed English reply.");
        EXPECT(store.LoadMcfOutboxEnvelope(replayed.envelopeId)->ackState == "ACKNOWLEDGED");

        auto const receipt = store.LoadMcfInboxReceipt(out.responseEnvelopeId);
        EXPECT(receipt.has_value());
        EXPECT(receipt->projectId == project);
        EXPECT(receipt->ackState == "RECEIVED");
        // Its own ordering scope: the original reply scope already holds the
        // first reply's sequence 1, so reusing it would be a sequence conflict.
        EXPECT(receipt->orderingScope.find("replay-reply:") == 0);

        // An acknowledged successor is a duplicate, not a second delivery.
        auto const again = dispatcher.DeliverReplay(replayed.envelopeId,
            [](McfOutboxRecord const&) { mcf::DeliveryAttempt a; a.ok = true; return a; });
        EXPECT(!again.delivered);
        EXPECT(again.duplicate);
    }

    // A prior receipt says an identity was used; it does not say the request is
    // the same one. This is the Deliver-level counterpart of the store's
    // canonical-bytes idempotency check, which the dispatcher's receipt
    // pre-check used to bypass by classifying on result kind alone.
    void TestDeliverIdempotencyComparesPayload(fs::path const& root)
    {
        Storage store(root / "deliver-idempotency.db");
        std::string const project = Uuid("deliver.idem.project");
        mcf::McfDispatcher dispatcher(store);

        mcf::DispatchRequest request;
        request.projectId = project;
        request.approvedEpoch = "1";
        request.sessionId = "session-1";
        request.contributionId = "contribution-1";
        request.contextDigest = "context-1";
        request.operationKey = "deliver.idem.op";
        request.orderingScope = "deliver-idem:" + project;
        request.recipient = "hermes-agent";
        request.payloadType = "TestPrompt";
        request.payload = "{\"prompt\":\"first\"}";

        int invocations = 0;
        auto const deliver = [&](McfOutboxRecord const&) -> mcf::DeliveryAttempt
        {
            ++invocations;
            mcf::DeliveryAttempt attempt;
            attempt.ok = true;
            attempt.responseText = "An English reply.";
            return attempt;
        };

        auto const first = dispatcher.Deliver(request, deliver);
        EXPECT(first.delivered);
        EXPECT(invocations == 1);

        // Same identity, same canonical bytes: a duplicate, sent once.
        auto const repeat = dispatcher.Deliver(request, deliver);
        EXPECT(repeat.duplicate);
        EXPECT(!repeat.delivered);
        EXPECT(invocations == 1);

        // Same identity, different payload: an idempotency conflict. It must
        // not be reported as a duplicate, which would hide the reuse.
        auto different = request;
        different.payload = "{\"prompt\":\"second\"}";
        auto const conflict = dispatcher.Deliver(different, deliver);
        EXPECT(!conflict.duplicate);
        EXPECT(!conflict.delivered);
        EXPECT(invocations == 1);
        EXPECT(conflict.errorEn.find("different input") != std::string::npos);

        // The original delivery is unchanged, and the conflict probe consumed
        // no ordering sequence: a burned number is a permanent gap that holds
        // every later envelope in the scope.
        EXPECT(store.LoadMcfOutboxEnvelope(first.envelopeId).has_value());
        EXPECT(store.NextMcfOutboxSequence(request.orderingScope) == 2);
    }

    // Two deliveries in one caller ordering scope must not both write reply
    // sequence 1 into the same reply scope: the inbox refuses the second as a
    // SEQUENCE_CONFLICT and its prompt is dead-lettered.
    void TestDispatcherReplyScopesAreUniquePerDelivery(fs::path const& root)
    {
        Storage store(root / "dispatcher-reply-scope.db");
        std::string const project = Uuid("dispatcher.reply.project");
        mcf::McfDispatcher dispatcher(store);

        mcf::DispatchRequest request;
        request.projectId = project;
        request.approvedEpoch = "1";
        request.sessionId = "session-1";
        request.contributionId = "contribution-1";
        request.contextDigest = "context-1";
        request.operationKey = "dispatcher.reply.op1";
        request.orderingScope = "dispatcher-reply:" + project;
        request.recipient = "hermes-agent";
        request.payloadType = "TestPrompt";
        request.payload = "{\"prompt\":\"first\"}";

        auto const deliver = [](McfOutboxRecord const&) -> mcf::DeliveryAttempt
        {
            mcf::DeliveryAttempt attempt;
            attempt.ok = true;
            attempt.responseText = "An English reply.";
            return attempt;
        };

        auto const first = dispatcher.Deliver(request, deliver);
        EXPECT(first.delivered);
        request.operationKey = "dispatcher.reply.op2";
        request.payload = "{\"prompt\":\"second\"}";
        auto const second = dispatcher.Deliver(request, deliver);
        EXPECT(second.delivered);
        EXPECT(!second.deadLettered);

        auto const firstReply = store.LoadMcfInboxReceipt(first.responseEnvelopeId);
        auto const secondReply = store.LoadMcfInboxReceipt(second.responseEnvelopeId);
        EXPECT(firstReply.has_value());
        EXPECT(secondReply.has_value());
        // Each reply scope names its own outbound envelope, so the two cannot
        // collide and neither is ambiguous when read back.
        EXPECT(firstReply->orderingScope.find(first.envelopeId) != std::string::npos);
        EXPECT(secondReply->orderingScope.find(second.envelopeId) != std::string::npos);
        EXPECT(firstReply->orderingScope != secondReply->orderingScope);
    }

    void TestDispatcherExpiryOnlyDisposableAfterFiveMinutes(fs::path const& root)
    {
        fs::path const path = root / "dispatcher-expiry.db";
        std::string const project = Uuid("dispatcher.expire.project");
        std::string const scope = "project:" + project;
        {
            Storage store(path);
            mcf::McfDispatcher dispatcher(store);

            auto const heartbeat = MakeEnvelope("dispatcher.expire.heartbeat", 1, project, scope,
                                                "HEARTBEAT_DISPOSABLE");
            Enqueue(store, heartbeat, "dispatcher.expire.op1");

            // One millisecond short of five minutes: still refused.
            auto const early = dispatcher.ExpireDisposable(heartbeat.envelopeId, "2026-12-09T09:04:59.999Z");
            EXPECT(!early.expired);
            EXPECT(early.errorEn.find("five minutes") != std::string::npos);
            EXPECT(store.LoadMcfOutboxEnvelope(heartbeat.envelopeId)->ackState == "QUEUED");

            // Before its creation the age is unprovable, so it refuses.
            auto const backwards = dispatcher.ExpireDisposable(heartbeat.envelopeId, "2026-12-09T08:59:59.000Z");
            EXPECT(!backwards.expired);
            EXPECT(backwards.errorEn.find("unprovable") != std::string::npos);

            // Exactly five minutes: permitted.
            auto const atBound = dispatcher.ExpireDisposable(heartbeat.envelopeId, "2026-12-09T09:05:00.000Z");
            EXPECT(atBound.expired);
            EXPECT(store.LoadMcfOutboxEnvelope(heartbeat.envelopeId)->ackState == "EXPIRED_DISPOSABLE");

            // Terminal: a second expiry changes nothing and says why.
            auto const again = dispatcher.ExpireDisposable(heartbeat.envelopeId, "2026-12-09T09:06:00.000Z");
            EXPECT(!again.expired);
            EXPECT(again.errorEn.find("terminal") != std::string::npos);

            // A material control message never expires, however old.
            auto const control = MakeEnvelope("dispatcher.expire.control", 2, project, scope);
            Enqueue(store, control, "dispatcher.expire.op2");
            auto const refused = dispatcher.ExpireDisposable(control.envelopeId, "2026-12-10T09:00:00.000Z");
            EXPECT(!refused.expired);
            EXPECT(refused.errorEn.find("disposable heartbeat") != std::string::npos);
            EXPECT(refused.errorEn.find(control.messageClass) != std::string::npos);
            EXPECT(store.LoadMcfOutboxEnvelope(control.envelopeId)->ackState == "QUEUED");

            // An unknown identity is refused, never treated as an empty envelope.
            auto const missing = dispatcher.ExpireDisposable(Uuid("dispatcher.expire.missing"),
                                                            "2026-12-10T09:00:00.000Z");
            EXPECT(!missing.expired);
        }
        {
            // Restart: the disposition is durable and the control traffic is
            // still the only due envelope.
            Storage reopened(path);
            EXPECT(reopened.LoadMcfOutboxEnvelope(Uuid("dispatcher.expire.heartbeat"))->ackState ==
                   "EXPIRED_DISPOSABLE");
            auto const due = reopened.LoadDueMcfOutbox(project, "2026-12-10T09:00:00.000Z");
            EXPECT(due.size() == 1);
            EXPECT(due[0].envelope.messageClass == "TASK_CONTROL");
        }
    }

    void TestDispatcherSupersedeMarksAndScopes(fs::path const& root)
    {
        fs::path const path = root / "dispatcher-supersede.db";
        std::string const project = Uuid("dispatcher.supersede.project");
        std::string const other = Uuid("dispatcher.supersede.other");
        std::string const scope = "project:" + project;
        {
            Storage store(path);
            mcf::McfDispatcher dispatcher(store);

            auto const first = MakeEnvelope("dispatcher.supersede.env1", 1, project, scope);
            auto const second = MakeEnvelope("dispatcher.supersede.env2", 2, project, scope);
            auto const elsewhere = MakeEnvelope("dispatcher.supersede.env3", 1, other, "project:" + other);
            auto const acknowledged = MakeEnvelope("dispatcher.supersede.env4", 3, project, scope);
            Enqueue(store, first, "dispatcher.supersede.op1");
            Enqueue(store, second, "dispatcher.supersede.op2");
            Enqueue(store, elsewhere, "dispatcher.supersede.op3");
            Enqueue(store, acknowledged, "dispatcher.supersede.op4");
            EXPECT(store.BeginMcfOutboxAttempt(acknowledged.envelopeId, "2026-12-09T09:00:00.000Z"));
            EXPECT(store.AcknowledgeMcfOutboxEnvelope(acknowledged.envelopeId, "2026-12-09T09:00:01.000Z"));

            // Invalid requests are refused before anything is marked.
            EXPECT(!dispatcher.Supersede("not-a-uuid", "reason").ok);
            EXPECT(!dispatcher.Supersede(project, "").ok);

            auto const applied = dispatcher.Supersede(project, "plan superseded");
            EXPECT(applied.ok);
            EXPECT(applied.count == 2);
            EXPECT(dispatcher.Supersede(project, "again").count == 0);

            // Marked, never deleted; other projects and delivered traffic are
            // untouched.
            auto const a = store.LoadMcfOutboxEnvelope(first.envelopeId);
            EXPECT(a.has_value());
            EXPECT(a->superseded);
            EXPECT(a->envelope.payload == first.payload);
            EXPECT(a->lastError == "plan superseded");
            EXPECT(!store.LoadMcfOutboxEnvelope(elsewhere.envelopeId)->superseded);
            EXPECT(!store.LoadMcfOutboxEnvelope(acknowledged.envelopeId)->superseded);
            EXPECT(store.LoadDueMcfOutbox(project, "2026-12-09T23:59:59.000Z").empty());
            EXPECT(store.LoadDueMcfOutbox(other, "2026-12-09T23:59:59.000Z").size() == 1);

            // Filters select a subset: epoch, context and session together.
            auto const scoped = MakeEnvelope("dispatcher.supersede.env5", 4, project, scope);
            Enqueue(store, scoped, "dispatcher.supersede.op5", "", "QUEUED", "context-9");
            auto const filtered = dispatcher.Supersede(project, "context changed",
                                                       std::optional<std::string>("1"),
                                                       std::optional<std::string>("context-9"),
                                                       std::optional<std::string>("session-1"));
            EXPECT(filtered.ok);
            EXPECT(filtered.count == 1);
            EXPECT(store.LoadMcfOutboxEnvelope(scoped.envelopeId)->superseded);
        }
        {
            // Restart: supersession is a durable mark on the retained row.
            Storage reopened(path);
            auto const row = reopened.LoadMcfOutboxEnvelope(Uuid("dispatcher.supersede.env1"));
            EXPECT(row.has_value());
            EXPECT(row->superseded);
        }
    }

    // ------------------------------------------------------------------
    // Bounded reconciliation of a row left SENDING by an interruption
    // ------------------------------------------------------------------

    void TestReconcileSendingAfterInterruption(fs::path const& root)
    {
        fs::path const path = root / "reconcile.db";
        std::string const project = Uuid("reconcile.project");
        std::string const scope = "project:" + project;
        std::string const unresolvedId = Uuid("reconcile.unresolved");
        std::string const resolvedId = Uuid("reconcile.resolved");
        std::string const t0 = "2026-12-09T09:00:00.000Z";
        {
            Storage store(path);
            mcf::McfDispatcher dispatcher(store);

            auto const first = MakeEnvelope("reconcile.env1", 1, project, scope);
            auto const second = MakeEnvelope("reconcile.env2", 2, project, scope);
            Enqueue(store, first, "reconcile.op1");
            Enqueue(store, second, "reconcile.op2");
            DeadLetter(store, first.envelopeId, t0);
            DeadLetter(store, second.envelopeId, t0);

            mcf::ReplayRequest request;
            request.projectId = project;
            request.currentApprovedEpoch = "1";
            request.authorizationRef = "recovery-action-3";
            request.deadLetterEnvelopeId = first.envelopeId;
            request.newEnvelopeId = unresolvedId;
            EXPECT(dispatcher.Replay(request).replayed);
            request.deadLetterEnvelopeId = second.envelopeId;
            request.newEnvelopeId = resolvedId;
            EXPECT(dispatcher.Replay(request).replayed);

            // Simulate the crash: the durable attempt began and nothing followed.
            EXPECT(store.BeginMcfOutboxAttempt(unresolvedId, t0));
            EXPECT(store.BeginMcfOutboxAttempt(resolvedId, t0));
            EXPECT(store.LoadMcfOutboxEnvelope(unresolvedId)->ackState == "SENDING");
            EXPECT(store.LoadMcfOutboxEnvelope(resolvedId)->ackState == "SENDING");

            // The second attempt's reply had already been durably admitted
            // before the interruption. Its ordering scope is the one
            // CompleteDelivery derives for a replay successor.
            auto const reply = Incoming(MakeEnvelope("reconcile.reply", 1, project, "replay-reply:" + resolvedId));
            EXPECT(store.AdmitMcfInboxEnvelope(reply, Expectation(project), t0).admitted);

            // DeliverReplay never guesses while the row is SENDING.
            auto const refused = dispatcher.DeliverReplay(resolvedId, [](McfOutboxRecord const&)
            {
                mcf::DeliveryAttempt attempt;
                attempt.ok = true;
                return attempt;
            });
            EXPECT(!refused.delivered);
            EXPECT(refused.errorEn.find("not in a deliverable state") != std::string::npos);

            // Bounded reconciliation: durable reply evidence completes the row.
            auto const completed = dispatcher.ReconcileSendingDelivery(resolvedId);
            EXPECT(completed.dispositionRecorded);
            EXPECT(completed.replyAdmitted);
            EXPECT(!completed.unresolved);
            EXPECT(completed.ackState == "ACKNOWLEDGED");
            EXPECT(store.LoadMcfOutboxEnvelope(resolvedId)->ackState == "ACKNOWLEDGED");

            // Without evidence the outcome stays unknown, as a BLOCKED
            // disposition that is not retried automatically.
            auto const unknown = dispatcher.ReconcileSendingDelivery(unresolvedId);
            EXPECT(unknown.dispositionRecorded);
            EXPECT(!unknown.replyAdmitted);
            EXPECT(unknown.unresolved);
            EXPECT(unknown.ackState == "BLOCKED");
            auto const blocked = store.LoadMcfOutboxEnvelope(unresolvedId);
            EXPECT(blocked->ackState == "BLOCKED");
            EXPECT(blocked->lastError.find("unknown") != std::string::npos);
            EXPECT(store.LoadDueMcfOutbox(project, "2026-12-09T23:59:59.000Z").empty());

            // A second reconciliation changes nothing: the row is no longer SENDING.
            auto const again = dispatcher.ReconcileSendingDelivery(unresolvedId);
            EXPECT(!again.dispositionRecorded);
            EXPECT(!again.replyAdmitted && !again.unresolved);
            EXPECT(again.ackState == "BLOCKED");

            auto const missing = dispatcher.ReconcileSendingDelivery(Uuid("reconcile.missing"));
            EXPECT(!missing.dispositionRecorded);
            EXPECT(missing.errorEn.find("No outbound envelope") != std::string::npos);
        }
        {
            // Restart: both dispositions are durable, and the unresolved attempt
            // is recorded as UNKNOWN rather than as a measured failure.
            Storage reopened(path);
            EXPECT(reopened.LoadMcfOutboxEnvelope(resolvedId)->ackState == "ACKNOWLEDGED");
            EXPECT(reopened.LoadMcfOutboxEnvelope(unresolvedId)->ackState == "BLOCKED");
            auto const attempts = reopened.LoadMcfOutboxAttempts(unresolvedId);
            EXPECT(!attempts.empty());
            EXPECT(attempts.back().outcome == "UNKNOWN");
        }
    }

    // ------------------------------------------------------------------
    // Expiry versus an in-flight acknowledgement: exactly one disposition
    // ------------------------------------------------------------------

    void TestExpiryIsSerializedAgainstAcknowledgement(fs::path const& root)
    {
        Storage store(root / "expire-race.db");
        std::string const project = Uuid("expire.race.project");
        std::string const scope = "project:" + project;
        mcf::McfDispatcher dispatcher(store);

        auto const acknowledgedFirst = MakeEnvelope("expire.race.ack", 1, project, scope, "HEARTBEAT_DISPOSABLE");
        auto const expiredFirst = MakeEnvelope("expire.race.exp", 2, project, scope, "HEARTBEAT_DISPOSABLE");
        Enqueue(store, acknowledgedFirst, "expire.race.op1");
        Enqueue(store, expiredFirst, "expire.race.op2");

        std::string const t0 = "2026-12-09T09:00:00.000Z";
        std::string const later = "2026-12-09T09:10:00.000Z";

        // Ordering A: the in-flight acknowledgement commits first, so expiry
        // observes the terminal state and changes nothing.
        EXPECT(store.BeginMcfOutboxAttempt(acknowledgedFirst.envelopeId, t0));
        EXPECT(store.AcknowledgeMcfOutboxEnvelope(acknowledgedFirst.envelopeId, t0));
        auto const late = dispatcher.ExpireDisposable(acknowledgedFirst.envelopeId, later);
        EXPECT(!late.expired);
        EXPECT(store.LoadMcfOutboxEnvelope(acknowledgedFirst.envelopeId)->ackState == "ACKNOWLEDGED");

        // Ordering B: expiry commits first, and the late acknowledgement is
        // refused. Exactly one terminal disposition is ever recorded.
        EXPECT(store.BeginMcfOutboxAttempt(expiredFirst.envelopeId, t0));
        auto const won = dispatcher.ExpireDisposable(expiredFirst.envelopeId, later);
        EXPECT(won.expired);
        EXPECT(!store.AcknowledgeMcfOutboxEnvelope(expiredFirst.envelopeId, later));
        EXPECT(store.LoadMcfOutboxEnvelope(expiredFirst.envelopeId)->ackState == "EXPIRED_DISPOSABLE");
        auto const attempts = store.LoadMcfOutboxAttempts(expiredFirst.envelopeId);
        EXPECT(attempts.size() == 1); // the SENDING attempt was closed, not appended to
        EXPECT(attempts[0].outcome == "EXPIRED_DISPOSABLE");

        // The age bound is part of the serialized decision: a direct caller
        // cannot expire a row younger than the threshold, and an unprovable
        // threshold fails closed.
        auto const young = MakeEnvelope("expire.race.young", 3, project, scope, "HEARTBEAT_DISPOSABLE");
        Enqueue(store, young, "expire.race.op3");
        EXPECT(!store.ExpireDisposableMcfEnvelope(young.envelopeId, "2026-12-09T09:00:00.001Z",
                                                  "2026-12-09T08:55:00.001Z"));
        EXPECT(store.LoadMcfOutboxEnvelope(young.envelopeId)->ackState == "QUEUED");
        EXPECT(!store.ExpireDisposableMcfEnvelope(young.envelopeId, later, ""));
        EXPECT(store.LoadMcfOutboxEnvelope(young.envelopeId)->ackState == "QUEUED");
        EXPECT(store.ExpireDisposableMcfEnvelope(young.envelopeId, later, "2026-12-09T09:00:00.000Z"));
        EXPECT(store.LoadMcfOutboxEnvelope(young.envelopeId)->ackState == "EXPIRED_DISPOSABLE");
    }

    // ------------------------------------------------------------------
    // C09 B5 queue fairness: priority lanes are served first
    // ------------------------------------------------------------------

    void TestDueQueueServesPriorityClassesFirst(fs::path const& root)
    {
        Storage store(root / "priority.db");
        std::string const project = Uuid("priority.project");
        std::string const bulkScope = "project:" + project + ":bulk";
        std::string const controlScope = "project:" + project + ":control";
        Enqueue(store, MakeEnvelope("priority.bulk", 1, project, bulkScope, "BULK"), "priority.op1");
        Enqueue(store, MakeEnvelope("priority.control", 1, project, controlScope, "EMERGENCY_CONTROL"),
                "priority.op2");

        std::string const t = "2026-12-09T09:00:00.000Z";
        // The bulk row sorts first by scope alone; the lane order must win so a
        // bulk backlog cannot consume the whole limit and starve control.
        auto const bounded = store.LoadDueMcfOutbox(project, t, 1);
        EXPECT(bounded.size() == 1);
        EXPECT(bounded[0].envelope.messageClass == "EMERGENCY_CONTROL");

        auto const all = store.LoadDueMcfOutbox(project, t);
        EXPECT(all.size() == 2);
        EXPECT(all[0].envelope.messageClass == "EMERGENCY_CONTROL");
        EXPECT(all[1].envelope.messageClass == "BULK");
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
        { "envelope recipients refuse control characters", TestEnvelopeRecipientsRefuseControlCharacters },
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
        { "dispatcher defaults are the registered bounds", TestDispatcherRegisteredBounds },
        { "dispatcher replay is explicit, linked and durable", TestDispatcherReplayIsExplicitLinkedAndDurable },
        { "dispatcher delivers a replay successor", TestDispatcherDeliversReplaySuccessor },
        { "deliver idempotency compares request bytes", TestDeliverIdempotencyComparesPayload },
        { "dispatcher reply scopes are unique per delivery", TestDispatcherReplyScopesAreUniquePerDelivery },
        { "dispatcher expiry: disposable only, five-minute bound", TestDispatcherExpiryOnlyDisposableAfterFiveMinutes },
        { "dispatcher supersede marks and scopes", TestDispatcherSupersedeMarksAndScopes },
        { "reconcile a row left SENDING by an interruption", TestReconcileSendingAfterInterruption },
        { "expiry is serialized against acknowledgement", TestExpiryIsSerializedAgainstAcknowledgement },
        { "due queue serves priority classes first", TestDueQueueServesPriorityClassesFirst },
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
