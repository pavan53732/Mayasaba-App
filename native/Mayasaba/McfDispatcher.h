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
        int maxAttempts{4};
        // Redeliveries after 2, 5 and 15 seconds.
        std::array<std::chrono::milliseconds, 3> backoffMs{
            std::chrono::milliseconds(2000),
            std::chrono::milliseconds(5000),
            std::chrono::milliseconds(15000)};
        // Injectable so a test need not sleep. Empty means real sleep.
        std::function<void(std::chrono::milliseconds)> waitFor;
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

            // C09 step 4: an identity that already has a receipt is never
            // delivered a second time.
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
                    out.duplicate = true;
                    out.errorEn = "This operation was already recorded; no second delivery was made.";
                    return out;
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

            for (int attempt = 1; attempt <= policy_.maxAttempts; ++attempt)
            {
                out.attempts = attempt;
                if (!storage_.BeginMcfOutboxAttempt(envelope.envelopeId, detail::UtcNow()))
                {
                    auto const current = storage_.LoadMcfOutboxEnvelope(envelope.envelopeId);
                    out.errorEn = "The outbound prompt is no longer deliverable (state " +
                        (current.has_value() ? current->ackState : std::string("missing")) + ").";
                    if (current.has_value() && current->ackState == "ACKNOWLEDGED") out.duplicate = true;
                    return out;
                }

                auto const attempted = storage_.LoadMcfOutboxEnvelope(envelope.envelopeId);
                if (!attempted.has_value())
                {
                    out.errorEn = "The outbound prompt disappeared after its attempt was recorded.";
                    return out;
                }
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
                        if (storage_.RecordMcfOutboxFailure(envelope.envelopeId, "FAILED", out.errorEn, "", 1,
                                                           detail::UtcNow()))
                        {
                            auto const after = storage_.LoadMcfOutboxEnvelope(envelope.envelopeId);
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
                    return CompleteDelivery(request, envelope.envelopeId, result, out);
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
                    retry = storage_.RecordMcfOutboxFailure(envelope.envelopeId, outcome, error, retryAt,
                                                           policy_.maxAttempts, detail::UtcNow());
                    auto const current = storage_.LoadMcfOutboxEnvelope(envelope.envelopeId);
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

    private:
        void Wait(std::chrono::milliseconds delay) const
        {
            if (delay.count() <= 0) return;
            if (policy_.waitFor) policy_.waitFor(delay);
            else std::this_thread::sleep_for(delay);
        }

        DispatchOutcome& CompleteDelivery(DispatchRequest const& request, std::string const& outboxEnvelopeId,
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
                McfOutboxRecord incoming;
                auto& reply = incoming.envelope;
                reply.envelopeId = NewUuid();
                reply.messageClass = "TASK_CONTROL";
                reply.sender = request.recipient;
                reply.recipients = { "ORCHESTRATOR" };
                reply.projectId = request.projectId;
                reply.approvedEpoch = request.approvedEpoch;
                reply.operationId = StableOperationUuid(request.projectId, request.operationKey + ".reply");
                reply.effectId = NewUuid();
                reply.orderingScope = request.orderingScope + ":reply";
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

                incoming.sessionId = request.sessionId;
                incoming.contributionId = request.contributionId;
                incoming.contextDigest = request.contextDigest;

                McfInboundExpectation expected;
                expected.projectId = request.projectId;
                expected.approvedEpoch = request.approvedEpoch;
                expected.sessionId = request.sessionId;
                expected.contributionId = request.contributionId;
                expected.contextDigest = request.contextDigest;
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
