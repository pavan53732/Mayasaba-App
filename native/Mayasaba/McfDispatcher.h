#pragma once
// Layer 3: MCF-v2 dispatcher (Message Delivery, authoritative machine #3).
//
// This is the one place the controller hands an outbound prompt to a CLI
// adapter, and it exists so that hand-off is durable before it is physical:
//
//   1. the prompt is written as one validated MCF envelope in the outbox,
//      with a sequence allocated by the store for its ordering scope, inside
//      the same transaction as its command receipt (C09 steps 7-9);
//   2. the attempt is recorded (outbox_attempts + ack_state SENDING);
//   3. only then is the adapter invoked;
//   4. a successful CLI reply is persisted as an inbound envelope and admitted
//      through Storage::AdmitMcfInboxEnvelope before the caller may read it;
//   5. the outbox envelope is acknowledged only after that admission;
//   6. a failed attempt is recorded with the C06 retry schedule and
//      dead-lettered when the bound is exhausted.
//
// The recovery actions are separate, explicit and controller-invoked:
// Replay() creates a linked successor under current authority, DeliverReplay()
// continues that successor, ReconcileSendingDelivery() resolves a row an
// interrupted delivery left in SENDING, ExpireDisposable() retires declared
// heartbeat traffic after the five-minute bound, and Supersede() withholds
// queued traffic by marking it. None of them runs automatically, and a replay
// grants no fresh material authority.
//
// The invariants this enforces:
// - Nothing is delivered that was not persisted first; nothing is reported as
//   delivered that was not acknowledged.
// - At-least-once delivery is made safe by an idempotency identity derived
//   from the project and the logical operation, so a repeated call never
//   invokes the transport twice.
// - Every wait is bounded: a finite attempt count and the registered backoff.
//   There is no in-memory queue and no UI-thread work; the adapter owns the
//   transport and its own process supervision.
//
// No new state machine: the MCF envelope tables and their acknowledgement
// states belong to Message Delivery (#3); this class only drives them.
//
// NOTE ON LAYOUT: the definitions are inline in this header on purpose. The
// WinUI-independent native test target compiles TurnOrchestrator.cpp but has no
// entry for McfDispatcher.cpp, so a header-only implementation is what lets the
// same code be linked and exercised there without editing that project file.

#include "CanonicalJson.h"
#include "DeliveryContract.h"
#include "NativeIds.h"
#include "Sha256Hex.h"
#include "Storage.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace mayasaba::mcf
{
    namespace detail
    {
        inline std::string FormatUtc(std::chrono::system_clock::time_point when)
        {
            using namespace std::chrono;
            auto const sinceEpoch = duration_cast<milliseconds>(when.time_since_epoch());
            std::time_t const seconds = system_clock::to_time_t(when);
            std::tm utc{};
            (void)gmtime_s(&utc, &seconds);
            auto const millis = static_cast<unsigned>(sinceEpoch.count() % 1000);
            char buffer[32]{};
            std::snprintf(buffer, sizeof buffer, "%04d-%02d-%02dT%02d:%02d:%02d.%03uZ",
                utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                utc.tm_hour, utc.tm_min, utc.tm_sec, millis);
            return buffer;
        }

        inline std::string UtcNow()
        {
            return FormatUtc(std::chrono::system_clock::now());
        }

        inline std::string UtcAfter(std::chrono::milliseconds delta)
        {
            return FormatUtc(std::chrono::system_clock::now() + delta);
        }

        // Parses exactly the canonical UTC form this module writes
        // (YYYY-MM-DDTHH:MM:SS.mmmZ). The value is round-tripped through
        // FormatUtc because _mkgmtime64 normalizes impossible dates (month 13,
        // day 32) instead of rejecting them: a timestamp is canonical only if
        // it formats back unchanged. Returns nullopt rather than a guess, so an
        // unprovable age fails closed at the caller.
        inline std::optional<std::chrono::system_clock::time_point> ParseUtc(std::string_view text)
        {
            using namespace std::chrono;
            if (text.size() != 24) return std::nullopt;
            auto const digit = [&](std::size_t index) -> int
            {
                char const c = text[index];
                return (c >= '0' && c <= '9') ? c - '0' : -1;
            };
            auto const number = [&](std::size_t index, std::size_t width) -> int
            {
                int value = 0;
                for (std::size_t k = 0; k < width; ++k)
                {
                    int const d = digit(index + k);
                    if (d < 0) return -1;
                    value = value * 10 + d;
                }
                return value;
            };
            if (text[4] != '-' || text[7] != '-' || text[10] != 'T' || text[13] != ':' ||
                text[16] != ':' || text[19] != '.' || text[23] != 'Z')
                return std::nullopt;
            int const year = number(0, 4), month = number(5, 2), day = number(8, 2);
            int const hour = number(11, 2), minute = number(14, 2), second = number(17, 2);
            int const millis = number(20, 3);
            if (year < 0 || month < 0 || day < 0 || hour < 0 || minute < 0 || second < 0 || millis < 0)
                return std::nullopt;
            std::tm utc{};
            utc.tm_year = year - 1900;
            utc.tm_mon = month - 1;
            utc.tm_mday = day;
            utc.tm_hour = hour;
            utc.tm_min = minute;
            utc.tm_sec = second;
            std::time_t const seconds = static_cast<std::time_t>(_mkgmtime64(&utc));
            if (seconds == static_cast<std::time_t>(-1)) return std::nullopt;
            auto const parsed = system_clock::from_time_t(seconds) + milliseconds(millis);
            if (FormatUtc(parsed) != std::string(text)) return std::nullopt;
            return parsed;
        }

        // Subtracts from a supplied canonical timestamp. Empty when the
        // reference is unparseable, so a caller can fail closed instead of
        // comparing against a guess.
        inline std::string UtcMinus(std::string_view reference, std::chrono::milliseconds delta)
        {
            auto const parsed = ParseUtc(reference);
            if (!parsed.has_value()) return {};
            return FormatUtc(*parsed - delta);
        }

        inline std::string JsonString(std::string_view value)
        {
            std::string out = "\"";
            for (unsigned char const c : value)
            {
                switch (c)
                {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20)
                    {
                        char buffer[8]{};
                        std::snprintf(buffer, sizeof buffer, "\\u%04x", static_cast<unsigned>(c));
                        out += buffer;
                    }
                    else
                    {
                        out.push_back(static_cast<char>(c));
                    }
                    break;
                }
            }
            out.push_back('"');
            return out;
        }
    }

    // The C06 D9 / C09 B5 registered bounds, named once so the driver, its
    // policy defaults and its tests all read the contract's values instead of
    // repeating literals that can drift apart.
    //
    // - receipt acknowledgement: 15 active seconds;
    // - three redeliveries after 2, 5 and 15 seconds (four attempts total);
    // - expiry: five minutes, and only for declared disposable heartbeat
    //   traffic. It can never apply to approval, task, council, context,
    //   publication or recovery traffic.
    inline constexpr std::chrono::milliseconds kReceiptAcknowledgementBound{ 15000 };
    inline constexpr std::array<std::chrono::milliseconds, 3> kRedeliverySchedule{
        std::chrono::milliseconds(2000),
        std::chrono::milliseconds(5000),
        std::chrono::milliseconds(15000) };
    inline constexpr int kDeliveryAttempts = 4;
    inline constexpr std::chrono::milliseconds kDisposableHeartbeatExpiry{ 5 * 60 * 1000 };

    // Derives the canonical UUID that identifies one logical dispatch. It is a
    // pure function of the project and the operation key, so a repeated call
    // presents the same identity and the store's idempotency check turns the
    // repeat into a duplicate instead of a second delivery.
    inline std::string StableOperationUuid(std::string_view projectId, std::string_view operationKey)
    {
        std::string const seed =
            "mayasaba-mcf-operation|" + std::string(projectId) + "|" + std::string(operationKey);
        auto const digest = mayasaba::Sha256Hex(seed);
        if (!digest.has_value()) throw std::runtime_error("Operation identity digest unavailable");
        std::string const& hex = *digest;
        // 8-4-4-4-12 over the first 16 bytes, with RFC 4122 version 4 and the
        // `a` variant nibble so the value satisfies IsCanonicalUuid.
        return hex.substr(0, 8) + "-" + hex.substr(8, 4) + "-4" + hex.substr(13, 3) +
               "-a" + hex.substr(17, 3) + "-" + hex.substr(20, 12);
    }

    // The ordering scope of the reply to one outbound envelope. It is a
    // function of the outbound envelope identity, not of the caller's scope
    // alone: two deliveries in one caller scope would otherwise both write
    // reply sequence 1 into the same scope, the second would be refused as a
    // SEQUENCE_CONFLICT and its prompt dead-lettered. A replay successor keeps
    // its established `replay-reply:` form, which the store's SENDING
    // reconciliation also derives. NOTE: the store still derives
    // `orderingScope + ":reply"` for an ordinary dispatch, so an interrupted
    // ordinary dispatch now reconciles to BLOCKED rather than being matched to
    // a reply that may belong to a different envelope; completing that
    // derivation is a Storage-owner change.
    inline std::string ReplyOrderingScope(delivery::OutboxEnvelope const& outbound,
                                          std::string_view outboxEnvelopeId)
    {
        if (!outbound.originalEnvelopeId.empty()) return "replay-reply:" + std::string(outboxEnvelopeId);
        return outbound.orderingScope + ":reply:" + std::string(outboxEnvelopeId);
    }

    // The adapter's answer, translated into what the dispatcher needs to know.
    // `ok` means the CLI produced a usable reply; `cancelled` is an explicit
    // Stop, which is terminal for this dispatch and never retried.
    struct DeliveryAttempt
    {
        bool ok{false};
        bool cancelled{false};
        bool timedOut{false};
        std::string responseText;
        std::string observedSessionRef;
        std::string errorMessage;
    };

    // Invoked with the durable outbox record (already persisted and in
    // SENDING). The adapter invocation lives here; the dispatcher keeps the
    // durability and ordering around it.
    using DeliverFn = std::function<DeliveryAttempt(McfOutboxRecord const&)>;

    struct DispatchRequest
    {
        std::string projectId;      // canonical UUID
        std::string approvedEpoch;  // canonical unsigned integer, as text
        std::string sessionId;
        std::string contributionId;
        std::string contextDigest;
        // Stable logical name of the operation (for example a turn, CLI and
        // stage). Together with the project it forms the idempotency identity.
        std::string operationKey;
        std::string orderingScope;
        std::string recipient;      // target CLI key
        std::string payloadType;
        std::string payload;        // JSON; canonicalized before persistence
    };

    struct DispatchOutcome
    {
        bool delivered{false};
        bool duplicate{false};
        bool deadLettered{false};
        bool cancelled{false};
        bool retried{false};
        int attempts{0};
        std::string operationId;
        std::string envelopeId;
        std::string responseEnvelopeId;
        std::string responseText;
        std::string observedSessionRef;
        std::string errorEn;
    };

    struct DispatcherPolicy
    {
        // C06 bound: the initial attempt plus three redeliveries. A material
        // obligation dead-letters when the bound is exhausted.
        int maxAttempts{ kDeliveryAttempts };
        // Redeliveries after 2, 5 and 15 seconds.
        std::array<std::chrono::milliseconds, 3> backoffMs = kRedeliverySchedule;
        // C06 D9 receipt bound. The transport is synchronous, so this driver
        // can only classify an attempt once it returns; it never discards a
        // returned reply for being late. The adapter's own wall-clock budget is
        // the pre-emptive limit.
        std::chrono::milliseconds receiptBound{ kReceiptAcknowledgementBound };
        // Injectable so a test need not sleep. Empty means real sleep.
        std::function<void(std::chrono::milliseconds)> waitFor;
    };

    // One explicit, controller-invoked replay of a dead-lettered envelope.
    //
    // C08 `ReplayEnvelope`: explicit recovery, the original effect identity and
    // fresh current authority. C09 B5: replay creates a new envelope id linked
    // to the original delivery/effect identity, rechecks current authority and
    // is never automated. This driver enforces the shape of that request; it
    // does not evaluate authority and it never replays on its own. A replay is
    // delivery only: the replayed material effect still needs its own fresh
    // authority when it executes.
    struct ReplayRequest
    {
        std::string projectId;             // canonical UUID
        std::string currentApprovedEpoch;  // canonical unsigned integer, as text
        std::string deadLetterEnvelopeId;
        // Identity of the explicit action that authorized this replay (a bound
        // UI action, decision or recovery operation). Required: an empty value
        // means nothing was authorized, so the replay is refused.
        std::string authorizationRef;
        // Optional. The store allocates a fresh UUID when empty.
        std::string newEnvelopeId;
    };

    struct ReplayOutcome
    {
        bool replayed{false};
        std::string envelopeId;
        std::string errorEn;
    };

    struct ExpiryOutcome
    {
        bool expired{false};
        std::string errorEn;
    };

    struct SupersedeOutcome
    {
        // The request was valid and executed; count may legitimately be zero.
        bool ok{false};
        std::size_t count{0};
        std::string errorEn;
    };

    // The result of resolving a row an interrupted delivery left in SENDING.
    // Nothing here retries the transport: a disposition is recorded and the
    // caller decides the next explicit action.
    struct ReconcileOutcome
    {
        bool dispositionRecorded{false};
        bool replyAdmitted{false}; // the durable reply was found; the prompt is acknowledged
        bool unresolved{false};    // no reply evidence; the row is BLOCKED, outcome unknown
        std::string ackState;
        std::string errorEn;
    };

    class McfDispatcher final
    {
    public:
        explicit McfDispatcher(Storage& storage, DispatcherPolicy policy = {})
            : storage_(storage), policy_(std::move(policy))
        {
        }

        McfDispatcher(McfDispatcher const&) = delete;
        McfDispatcher& operator=(McfDispatcher const&) = delete;

        DispatchOutcome Deliver(DispatchRequest const& request, DeliverFn const& deliver)
        {
            DispatchOutcome out;
            if (!deliver)
            {
                out.errorEn = "No delivery transport was supplied.";
                return out;
            }
            if (!canonical::IsCanonicalUuid(request.projectId))
            {
                out.errorEn = "A canonical project identity is required to dispatch a prompt.";
                return out;
            }
            if (!canonical::IsCanonicalUnsignedInteger(request.approvedEpoch))
            {
                out.errorEn = "A canonical approved epoch is required to dispatch a prompt.";
                return out;
            }
            if (request.operationKey.empty() || request.orderingScope.empty() || request.recipient.empty())
            {
                out.errorEn = "A prompt dispatch requires an operation key, an ordering scope and a recipient.";
                return out;
            }
            if (request.orderingScope.size() > 200)
            {
                // The reply scope appends a suffix, and an envelope's own scope
                // bound is 256.
                out.errorEn = "The ordering scope is too long to carry a reply scope.";
                return out;
            }
            if (policy_.maxAttempts < 1)
            {
                out.errorEn = "The delivery policy permits no attempt.";
                return out;
            }

            std::string const operationId = StableOperationUuid(request.projectId, request.operationKey);
            out.operationId = operationId;

            // Canonicalize before consulting the prior receipt: the receipt
            // records an outcome, not the request bytes, so deciding whether
            // this is the same operation requires the canonical request.
            auto const canonicalPayload = canonical::Canonicalize(request.payload);
            if (!canonicalPayload.ok())
            {
                out.errorEn = std::string("The prompt payload is not valid JSON (") +
                    canonical::ErrorCodeText(canonicalPayload.error) + ").";
                return out;
            }
            std::string const payload = canonicalPayload.bytes;
            auto const payloadDigest = mayasaba::Sha256Hex(payload);
            if (!payloadDigest.has_value())
            {
                out.errorEn = "The prompt payload digest is unavailable; nothing was sent.";
                return out;
            }

            // C09 step 4: an identity that already has a receipt is never
            // delivered a second time -- but a receipt alone does not say the
            // request is the same one. Classifying by result kind alone would
            // report a reused identity with different input as "already
            // recorded", which is exactly the idempotency conflict it is not.
            if (auto const prior = storage_.ReceiptForOperation(operationId); prior.has_value())
            {
                if (prior->resultKindUnreadable)
                {
                    out.errorEn = "The recorded outcome for this operation is unreadable; reconcile before retrying.";
                    return out;
                }
                switch (prior->resultKind)
                {
                case delivery::ResultKind::Committed:
                case delivery::ResultKind::Duplicate:
                {
                    // A committed dispatch receipt names the outbox envelope
                    // it produced, and that row carries the exact canonical
                    // payload presented the first time. A duplicate receipt
                    // has no record identity; its original digest is the only
                    // remaining link to the original bytes.
                    std::optional<std::string> priorBytes;
                    if (!prior->resultRecordId.empty())
                    {
                        if (auto const recorded = storage_.LoadMcfOutboxEnvelope(prior->resultRecordId);
                            recorded.has_value())
                            priorBytes = recorded->envelope.payload;
                    }
                    if (!priorBytes.has_value() && !prior->originalReceiptDigest.empty() &&
                        *payloadDigest == prior->originalReceiptDigest)
                    {
                        priorBytes = payload;
                    }

                    auto const decision = delivery::DecideIdempotency(priorBytes, payload);
                    if (decision == delivery::IdempotencyDecision::Conflict)
                    {
                        // The store's own refusal wording, so one condition is
                        // not described two ways.
                        out.errorEn = "This operation identity was already used with different input; "
                                      "the original receipt is unchanged.";
                        return out;
                    }
                    if (decision == delivery::IdempotencyDecision::ReturnDuplicate)
                    {
                        out.duplicate = true;
                        out.errorEn = "This operation was already recorded; no second delivery was made.";
                        return out;
                    }
                    // Same identity, but the recorded request cannot be
                    // compared with this one. Fail closed: "unverifiable" is
                    // not "the same".
                    out.errorEn = "This operation identity already has a recorded outcome that cannot be "
                                  "compared with this request; reconcile before retrying.";
                    return out;
                }
                case delivery::ResultKind::Refused:
                    out.errorEn = "This operation identity was refused: " + prior->errorMessage;
                    return out;
                case delivery::ResultKind::Unknown:
                    out.errorEn = "This operation's outcome is unknown and must be reconciled: " + prior->errorMessage;
                    return out;
                }
                out.errorEn = "The recorded outcome for this operation is unreadable; reconcile before retrying.";
                return out;
            }

            std::string const now = detail::UtcNow();
            delivery::OutboxEnvelope envelope;
            envelope.envelopeId = NewUuid();
            envelope.messageClass = "TASK_CONTROL";
            envelope.sender = "ORCHESTRATOR";
            envelope.recipients = { request.recipient };
            envelope.projectId = request.projectId;
            envelope.approvedEpoch = request.approvedEpoch;
            envelope.operationId = operationId;
            envelope.effectId = NewUuid();
            envelope.orderingScope = request.orderingScope;
            envelope.sequence = storage_.NextMcfOutboxSequence(request.orderingScope);
            envelope.correlationId = operationId;
            envelope.payloadType = request.payloadType.empty() ? std::string("ControllerPrompt") : request.payloadType;
            envelope.payload = payload;
            envelope.payloadDigest = *payloadDigest;
            envelope.createdAtUtc = now;
            envelope.ackRequired = true;

            auto const envelopeError = delivery::Validate(envelope);
            if (envelopeError != delivery::EnvelopeError::None)
            {
                out.errorEn = std::string("The outbound prompt envelope was refused: ") +
                    delivery::EnvelopeErrorText(envelopeError);
                return out;
            }

            McfOutboxRecord record;
            record.envelope = envelope;
            record.sessionId = request.sessionId;
            record.contributionId = request.contributionId;
            record.contextDigest = request.contextDigest;
            record.ackState = "QUEUED";
            record.updatedAtUtc = now;

            CommandCommit command;
            command.operationId = operationId;
            command.commandId = NewUuid();
            // Deterministic across repeats: the same operation presents the same
            // request bytes, so a race is a duplicate rather than a conflict.
            command.canonicalRequestBytes = payload;
            command.owner = "MCF_V2";
            command.recordedAtUtc = now;
            command.eventIds = { NewUuid() };

            // Persist before delivering. The outbox row and its receipt commit
            // in one transaction, and no adapter is invoked until this returns.
            delivery::CommandReceipt const receipt = storage_.EnqueueMcfEnvelope(command, record);
            if (receipt.resultKind == delivery::ResultKind::Duplicate)
            {
                out.duplicate = true;
                out.errorEn = "This operation was already recorded; no second delivery was made.";
                return out;
            }
            if (receipt.resultKind != delivery::ResultKind::Committed)
            {
                out.errorEn = "The outbound prompt was not persisted: " + receipt.errorMessage;
                return out;
            }
            out.envelopeId = envelope.envelopeId;
            return RunAttempts(envelope.envelopeId, request.operationKey + ".reply", deliver, out);
        }

        // Continues a replay successor created by Replay(). The ordinary
        // Deliver() path cannot carry it: its idempotency identity is the
        // original operation, whose receipt already exists, so it would report
        // a duplicate and the replayed message would never be sent. This path
        // is still explicit and controller-invoked; nothing calls it on its own.
        DispatchOutcome DeliverReplay(std::string const& envelopeId, DeliverFn const& deliver)
        {
            DispatchOutcome out;
            out.envelopeId = envelopeId;
            if (!deliver)
            {
                out.errorEn = "No delivery transport was supplied.";
                return out;
            }
            if (policy_.maxAttempts < 1)
            {
                out.errorEn = "The delivery policy permits no attempt.";
                return out;
            }
            auto const record = storage_.LoadMcfOutboxEnvelope(envelopeId);
            if (!record.has_value())
            {
                out.errorEn = "No outbound envelope exists with that identity.";
                return out;
            }
            out.operationId = record->envelope.operationId;
            // Only a replay successor: a fresh dispatch belongs to Deliver(),
            // whose enqueue/idempotency path this method deliberately skips.
            if (record->envelope.originalEnvelopeId.empty())
            {
                out.errorEn = "Only a replay successor may be delivered through the replay path.";
                return out;
            }
            if (record->superseded)
            {
                out.errorEn = "The replay successor was superseded and is not deliverable.";
                return out;
            }
            if (record->ackState == "ACKNOWLEDGED")
            {
                out.duplicate = true;
                out.errorEn = "This replay successor was already acknowledged; no second delivery was made.";
                return out;
            }
            if (record->ackState != "QUEUED" && record->ackState != "RETRY_WAIT")
            {
                // SENDING is deliberately excluded: after a restart it may
                // describe an effect whose physical outcome is unknown. That
                // row is resolved by ReconcileSendingDelivery(), which completes
                // it only from durable reply evidence and otherwise records the
                // unknown outcome as BLOCKED; a blind second attempt is the one
                // thing that must not happen.
                out.errorEn = "The replay successor is not in a deliverable state (" + record->ackState + ").";
                return out;
            }
            return RunAttempts(envelopeId, "mcf-replay-reply:" + envelopeId, deliver, out);
        }

        // Resolves an outbox row an interrupted delivery left in SENDING. It is
        // explicit and controller-invoked, performs one exact evidence query and
        // one transaction, and never invokes the transport again. When the reply
        // is durably present the row is acknowledged; otherwise the unknown
        // outcome is preserved as BLOCKED for an explicit later decision.
        ReconcileOutcome ReconcileSendingDelivery(std::string const& envelopeId)
        {
            ReconcileOutcome out;
            auto const result = storage_.ReconcileMcfOutboxSending(envelopeId, detail::UtcNow());
            out.ackState = result.ackState;
            out.errorEn = result.reasonEn;
            switch (result.outcome)
            {
            case McfSendingReconciliation::ReplyAdmitted:
                out.dispositionRecorded = true;
                out.replyAdmitted = true;
                break;
            case McfSendingReconciliation::Unresolved:
                out.dispositionRecorded = true;
                out.unresolved = true;
                break;
            case McfSendingReconciliation::NotSending:
            case McfSendingReconciliation::NotFound:
                break;
            }
            return out;
        }

        // Explicitly replays one dead-lettered envelope. C09 B5: a new envelope
        // linked to the original delivery/effect identity, under current
        // authority. A dead letter is replayed at most once, and the successor
        // is queued, not delivered: delivery is a separate explicit call.
        ReplayOutcome Replay(ReplayRequest const& request)
        {
            ReplayOutcome out;
            if (!canonical::IsCanonicalUuid(request.projectId))
            {
                out.errorEn = "A canonical project identity is required to replay an envelope.";
                return out;
            }
            if (!canonical::IsCanonicalUnsignedInteger(request.currentApprovedEpoch))
            {
                out.errorEn = "The current approved epoch is required to replay an envelope.";
                return out;
            }
            if (request.authorizationRef.empty())
            {
                out.errorEn = "A replay requires an explicit authorization reference; it is never performed automatically.";
                return out;
            }
            if (!request.newEnvelopeId.empty() && !canonical::IsCanonicalUuid(request.newEnvelopeId))
            {
                out.errorEn = "A supplied replay identity must be a canonical UUID.";
                return out;
            }
            // Project scope first: the store's replay checks the epoch against
            // the dead letter's own project, but it cannot know that the caller
            // meant this project, so a dead letter of another project must not
            // be reachable by id under this project's authority.
            auto const deadLetters = storage_.LoadMcfDeadLetters(request.projectId);
            McfDeadLetterRecord const* dead = nullptr;
            for (auto const& candidate : deadLetters)
            {
                if (candidate.envelopeId == request.deadLetterEnvelopeId) { dead = &candidate; break; }
            }
            if (!dead)
            {
                out.errorEn = "No dead letter for that envelope exists in this project.";
                return out;
            }
            if (!dead->replayedEnvelopeId.empty())
            {
                out.errorEn = "This dead letter already has a replay successor; a second replay would fork delivery.";
                return out;
            }
            if (dead->approvedEpoch != request.currentApprovedEpoch)
            {
                out.errorEn = "The supplied epoch is not the dead letter's epoch; the replay would use stale authority.";
                return out;
            }

            std::string const newEnvelopeId = request.newEnvelopeId.empty() ? NewUuid() : request.newEnvelopeId;
            // The authorization reference travels with the write: it is the
            // durable record that this replay was an explicit, authorized
            // action, and it must survive a restart.
            auto const replay = storage_.ReplayDeadLetterMcfEnvelope(
                request.deadLetterEnvelopeId, newEnvelopeId, request.currentApprovedEpoch,
                request.authorizationRef, detail::UtcNow());
            if (!replay.has_value())
            {
                out.errorEn = "The delivery store refused the replay; no new envelope was created.";
                return out;
            }
            out.replayed = true;
            out.envelopeId = newEnvelopeId;
            return out;
        }

        // Expires one declared disposable heartbeat envelope. C06 D9 / C09 B5:
        // five minutes minimum age, and only for HEARTBEAT_DISPOSABLE. Age is
        // read from the durable UTC timestamps because it must hold across a
        // restart; an unprovable age refuses. The pre-check here produces the
        // precise refusal text, and the same threshold is passed to the store so
        // the age and the state change commit in one serialized transaction: an
        // acknowledgement that commits first is seen there and wins, and a
        // caller cannot bypass the bound by calling the store directly.
        ExpiryOutcome ExpireDisposable(std::string const& envelopeId, std::string const& nowUtc = "")
        {
            ExpiryOutcome out;
            auto const record = storage_.LoadMcfOutboxEnvelope(envelopeId);
            if (!record.has_value())
            {
                out.errorEn = "No outbound envelope exists with that identity.";
                return out;
            }
            if (record->envelope.messageClass != "HEARTBEAT_DISPOSABLE")
            {
                out.errorEn = "Only declared disposable heartbeat traffic may expire; this envelope is " +
                    record->envelope.messageClass + ".";
                return out;
            }
            if (record->superseded)
            {
                out.errorEn = "The envelope is superseded and already withheld; expiry adds no disposition.";
                return out;
            }
            if (record->ackState == "ACKNOWLEDGED" || record->ackState == "DEAD_LETTERED" ||
                record->ackState == "EXPIRED_DISPOSABLE")
            {
                // Report the terminal disposition rather than an age refusal
                // that would describe a state expiry cannot change anyway.
                out.errorEn = "The envelope is already terminal (" + record->ackState + ").";
                return out;
            }
            std::string const nowText = nowUtc.empty() ? detail::UtcNow() : nowUtc;
            auto const createdAt = detail::ParseUtc(record->envelope.createdAtUtc);
            auto const now = detail::ParseUtc(nowText);
            if (!createdAt.has_value() || !now.has_value())
            {
                out.errorEn = "The envelope's age cannot be established from canonical UTC timestamps; expiry is refused.";
                return out;
            }
            auto const age = std::chrono::duration_cast<std::chrono::milliseconds>(*now - *createdAt);
            if (age < std::chrono::milliseconds(0))
            {
                out.errorEn = "The observation time precedes the envelope's creation; its age is unprovable and expiry is refused.";
                return out;
            }
            if (age < kDisposableHeartbeatExpiry)
            {
                out.errorEn = "Disposable heartbeat traffic expires only after five minutes; this envelope is younger.";
                return out;
            }
            std::string const createdBefore = detail::UtcMinus(nowText, kDisposableHeartbeatExpiry);
            out.expired = storage_.ExpireDisposableMcfEnvelope(envelopeId, nowText, createdBefore);
            if (!out.expired)
                out.errorEn = "The envelope was not in an expirable state at commit "
                              "(terminal, superseded, not disposable, or younger than the bound).";
            return out;
        }

        // Explicitly marks queued traffic of one project as superseded. The
        // rows are marked, never deleted: their payload, attempts and receipt
        // remain. The caller must already hold the decision that superseded the
        // work; this records its reason and does not evaluate that authority.
        SupersedeOutcome Supersede(std::string const& projectId, std::string const& reason,
                                   std::optional<std::string> const& approvedEpoch = std::nullopt,
                                   std::optional<std::string> const& contextDigest = std::nullopt,
                                   std::optional<std::string> const& sessionId = std::nullopt)
        {
            SupersedeOutcome out;
            if (!canonical::IsCanonicalUuid(projectId))
            {
                out.errorEn = "A canonical project identity is required to supersede envelopes.";
                return out;
            }
            if (reason.empty())
            {
                out.errorEn = "A supersede requires an explicit reason; it is never silent.";
                return out;
            }
            if (reason.size() > 500)
            {
                out.errorEn = "The supersede reason is too long to record.";
                return out;
            }
            if (approvedEpoch && !canonical::IsCanonicalUnsignedInteger(*approvedEpoch))
            {
                out.errorEn = "A supersede epoch filter must be a canonical unsigned integer.";
                return out;
            }
            if (contextDigest && contextDigest->empty())
            {
                out.errorEn = "A supersede context filter must not be empty.";
                return out;
            }
            if (sessionId && sessionId->empty())
            {
                out.errorEn = "A supersede session filter must not be empty.";
                return out;
            }
            out.count = storage_.SupersedeMcfEnvelopes(projectId, reason, approvedEpoch, contextDigest, sessionId);
            out.ok = true;
            return out;
        }

    private:
        void Wait(std::chrono::milliseconds delay) const
        {
            if (delay.count() <= 0) return;
            if (policy_.waitFor) policy_.waitFor(delay);
            else std::this_thread::sleep_for(delay);
        }

        // The shared bounded attempt loop for a durable outbox row. Both the
        // fresh dispatch and a replay successor run exactly these attempts:
        // record the attempt, invoke the transport, admit or record the
        // outcome, and wait the registered backoff before the next one.
        DispatchOutcome& RunAttempts(std::string const& outboxEnvelopeId, std::string const& replyOperationKey,
                                     DeliverFn const& deliver, DispatchOutcome& out)
        {
            for (int attempt = 1; attempt <= policy_.maxAttempts; ++attempt)
            {
                out.attempts = attempt;
                if (!storage_.BeginMcfOutboxAttempt(outboxEnvelopeId, detail::UtcNow()))
                {
                    auto const current = storage_.LoadMcfOutboxEnvelope(outboxEnvelopeId);
                    out.errorEn = "The outbound prompt is no longer deliverable (state " +
                        (current.has_value() ? current->ackState : std::string("missing")) + ").";
                    if (current.has_value() && current->ackState == "ACKNOWLEDGED") out.duplicate = true;
                    return out;
                }

                auto const attempted = storage_.LoadMcfOutboxEnvelope(outboxEnvelopeId);
                if (!attempted.has_value())
                {
                    out.errorEn = "The outbound prompt disappeared after its attempt was recorded.";
                    return out;
                }
                auto const attemptStarted = std::chrono::steady_clock::now();
                DeliveryAttempt result;
                try
                {
                    result = deliver(*attempted);
                }
                catch (std::exception const& transportError)
                {
                    result.errorMessage = std::string("The delivery transport raised: ") + transportError.what();
                }
                catch (...)
                {
                    result.errorMessage = "The delivery transport raised an unknown error.";
                }
                auto const elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - attemptStarted);
                if (!result.ok && !result.cancelled && !result.timedOut && elapsed >= policy_.receiptBound)
                {
                    // C06 D9: no receipt within 15 active seconds is a timeout.
                    // A returned reply is a receipt and is never discarded for
                    // having been slow; the transport cannot be pre-empted from
                    // here, so only a failed attempt is reclassified.
                    result.timedOut = true;
                    if (result.errorMessage.empty())
                        result.errorMessage = "No receipt was observed within the receipt bound.";
                }
                if (!result.observedSessionRef.empty()) out.observedSessionRef = result.observedSessionRef;

                if (result.cancelled)
                {
                    out.cancelled = true;
                    out.errorEn = result.errorMessage.empty()
                        ? std::string("Cancelled by explicit Stop.")
                        : result.errorMessage;
                    try
                    {
                        // An explicit Stop is terminal for this dispatch: the
                        // message was not delivered and must not be retried
                        // automatically. It stays visible as a dead letter so
                        // any manual replay is an explicit user action.
                        if (storage_.RecordMcfOutboxFailure(outboxEnvelopeId, "FAILED", out.errorEn, "", 1,
                                                           detail::UtcNow()))
                        {
                            auto const after = storage_.LoadMcfOutboxEnvelope(outboxEnvelopeId);
                            out.deadLettered = after.has_value() && after->ackState == "DEAD_LETTERED";
                        }
                    }
                    catch (std::exception const& recordError)
                    {
                        out.errorEn += std::string(" The cancelled attempt could not be recorded: ") +
                            recordError.what();
                    }
                    return out;
                }

                if (result.ok)
                {
                    return CompleteDelivery(outboxEnvelopeId, replyOperationKey, result, out);
                }

                std::string const error = result.errorMessage.empty()
                    ? std::string("The CLI invocation failed without a diagnostic.")
                    : result.errorMessage;
                std::string const outcome = result.timedOut ? "TIMEOUT" : "FAILED";
                std::chrono::milliseconds wait{ 0 };
                bool retry = false;
                try
                {
                    if (attempt < policy_.maxAttempts)
                    {
                        auto const index = static_cast<std::size_t>(attempt - 1);
                        if (index < policy_.backoffMs.size()) wait = policy_.backoffMs[index];
                    }
                    std::string const retryAt = wait.count() > 0 ? detail::UtcAfter(wait) : std::string{};
                    retry = storage_.RecordMcfOutboxFailure(outboxEnvelopeId, outcome, error, retryAt,
                                                           policy_.maxAttempts, detail::UtcNow());
                    auto const current = storage_.LoadMcfOutboxEnvelope(outboxEnvelopeId);
                    out.deadLettered = current.has_value() && current->ackState == "DEAD_LETTERED";
                    out.retried = current.has_value() && current->ackState == "RETRY_WAIT";
                }
                catch (std::exception const& recordError)
                {
                    out.errorEn = error + " (the failure could not be recorded: " + recordError.what() + ")";
                    return out;
                }
                out.errorEn = error;
                if (!retry || !out.retried || attempt >= policy_.maxAttempts)
                {
                    return out;
                }
                Wait(wait);
            }
            if (out.errorEn.empty()) out.errorEn = "The delivery bound was exhausted.";
            return out;
        }

        DispatchOutcome& CompleteDelivery(std::string const& outboxEnvelopeId, std::string const& replyOperationKey,
                                          DeliveryAttempt const& result, DispatchOutcome& out)
        {
            // An independent actor may have finished or superseded the outbox
            // row while the transport ran. A reply is usable only while this
            // attempt still owns the acknowledgement.
            auto const current = storage_.LoadMcfOutboxEnvelope(outboxEnvelopeId);
            if (!current.has_value() || current->ackState != "SENDING" || current->superseded)
            {
                out.errorEn = "The outbound prompt was no longer awaiting acknowledgement; its reply was not used.";
                return out;
            }

            try
            {
                std::string const& projectId = current->envelope.projectId;
                std::string const& approvedEpoch = current->envelope.approvedEpoch;
                std::string const recipient =
                    current->envelope.recipients.empty() ? std::string{} : current->envelope.recipients.front();

                McfOutboxRecord incoming;
                auto& reply = incoming.envelope;
                reply.envelopeId = NewUuid();
                reply.messageClass = "TASK_CONTROL";
                reply.sender = recipient;
                reply.recipients = { "ORCHESTRATOR" };
                reply.projectId = projectId;
                reply.approvedEpoch = approvedEpoch;
                reply.operationId = StableOperationUuid(projectId, replyOperationKey);
                reply.effectId = NewUuid();
                // One reply scope per outbound envelope, so a reply can never
                // collide with another delivery's reply in the same caller
                // scope (sequence 1 would be refused as a SEQUENCE_CONFLICT and
                // the second prompt dead-lettered).
                reply.orderingScope = ReplyOrderingScope(current->envelope, outboxEnvelopeId);
                reply.sequence = 1;
                reply.correlationId = current->envelope.operationId;
                reply.payloadType = "CliResponse";
                std::string replyPayload = "{\"response\":" + detail::JsonString(result.responseText) +
                    ",\"session_ref\":" + detail::JsonString(result.observedSessionRef) + "}";
                if (auto const canon = canonical::Canonicalize(replyPayload); canon.ok()) replyPayload = canon.bytes;
                reply.payload = replyPayload;
                auto const digest = mayasaba::Sha256Hex(reply.payload);
                if (!digest.has_value())
                {
                    out.errorEn = "The CLI reply digest is unavailable; it was not admitted.";
                    return out;
                }
                reply.payloadDigest = *digest;
                reply.createdAtUtc = detail::UtcNow();
                reply.ackRequired = true;

                incoming.sessionId = current->sessionId;
                incoming.contributionId = current->contributionId;
                incoming.contextDigest = current->contextDigest;

                McfInboundExpectation expected;
                expected.projectId = projectId;
                expected.approvedEpoch = approvedEpoch;
                expected.sessionId = current->sessionId;
                expected.contributionId = current->contributionId;
                expected.contextDigest = current->contextDigest;
                expected.requireSessionMatch = true;
                expected.requireContributionMatch = true;
                expected.requireContextMatch = true;

                McfInboundResult const admitted =
                    storage_.AdmitMcfInboxEnvelope(incoming, expected, detail::UtcNow());
                bool const usable = admitted.admitted || (admitted.duplicate && !admitted.heldForGap);
                if (!usable)
                {
                    out.errorEn = "The CLI reply was not admitted: " +
                        (admitted.rejectionCode.empty()
                            ? admitted.reasonEn
                            : admitted.rejectionCode + " " + admitted.reasonEn);
                    try
                    {
                        if (storage_.RecordMcfOutboxFailure(outboxEnvelopeId, "DEAD_LETTERED", out.errorEn, "",
                                                            1, detail::UtcNow()))
                        {
                            auto const after = storage_.LoadMcfOutboxEnvelope(outboxEnvelopeId);
                            out.deadLettered = after.has_value() && after->ackState == "DEAD_LETTERED";
                        }
                    }
                    catch (std::exception const& recordError)
                    {
                        out.errorEn += std::string(" The unadmitted reply could not be recorded: ") +
                            recordError.what();
                    }
                    return out;
                }

                if (!storage_.AcknowledgeMcfOutboxEnvelope(outboxEnvelopeId, detail::UtcNow()))
                {
                    out.errorEn = "The CLI reply was admitted but the outbound prompt could not be acknowledged; "
                                  "the reply is not used.";
                    return out;
                }

                out.delivered = true;
                out.responseEnvelopeId = reply.envelopeId;
                out.responseText = result.responseText;
            }
            catch (std::exception const& error)
            {
                out.errorEn = std::string("The CLI reply could not be admitted: ") + error.what();
            }
            return out;
        }

        Storage& storage_;
        DispatcherPolicy policy_;
    };
}
