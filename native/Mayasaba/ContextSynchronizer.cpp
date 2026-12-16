#include "ContextSynchronizer.h"

#include "CanonicalJson.h"
#include "NativeIds.h"
#include "Sha256Hex.h"

#include <bcrypt.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <exception>
#include <set>
#include <sstream>
#include <string_view>
#include <utility>

namespace mayasaba::plansync
{
    namespace
    {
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

        std::string UtcTimestampNow()
        {
            auto const now = std::chrono::system_clock::now();
            std::time_t const seconds = std::chrono::system_clock::to_time_t(now);
            std::tm utc{};
            gmtime_s(&utc, &seconds);
            auto const millis = std::chrono::duration_cast<std::chrono::milliseconds>(
                now.time_since_epoch()) % 1000;
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03lldZ",
                utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                utc.tm_hour, utc.tm_min, utc.tm_sec,
                static_cast<long long>(millis.count()));
            return buf;
        }

        std::optional<std::string> ComputeJcsSha256(std::string_view rawJson)
        {
            auto const canonical = mayasaba::canonical::Canonicalize(rawJson);
            if (!canonical.ok()) return std::nullopt;
            return mayasaba::Sha256Hex(canonical.bytes);
        }

        std::string SerializeStringArray(std::vector<std::string> const& values)
        {
            std::string out = "[";
            for (std::size_t i = 0; i < values.size(); ++i)
            {
                if (i > 0) out += ",";
                out += JsonQuote(values[i]);
            }
            out += "]";
            return out;
        }

        std::string SortedUniqueJsonArray(std::vector<std::string> values)
        {
            std::sort(values.begin(), values.end());
            values.erase(std::unique(values.begin(), values.end()), values.end());
            return SerializeStringArray(values);
        }

        // The one canonical byte form of a PlanContextSnapshot. The digest is
        // computed over exactly this string and the Context Synchronizer stores
        // exactly this string as canonical_payload; there is deliberately no
        // second serialization.
        std::string SerializePlanSnapshotForDigest(PlanContextSnapshot const& snap)
        {
            // Non-cyclic: references finalized graph_revision + graph_digest +
            // task_contract_digests.
            std::ostringstream os;
            os << "{"
               << "\"snapshot_id\":" << JsonQuote(snap.snapshotId) << ","
               << "\"project_id\":" << JsonQuote(snap.projectId) << ","
               << "\"request_id\":" << JsonQuote(snap.requestId) << ","
               << "\"approved_epoch\":\"" << snap.approvedEpoch << "\","
               << "\"graph_revision\":\"" << snap.graphRevision << "\","
               << "\"graph_digest\":" << JsonQuote(snap.graphDigest) << ","
               << "\"requirement_ids\":" << SortedUniqueJsonArray(snap.requirementIds) << ","
               << "\"decision_ids\":" << SortedUniqueJsonArray(snap.decisionIds) << ","
               << "\"task_contract_digests\":" << SortedUniqueJsonArray(snap.taskContractDigests)
               << "}";
            return os.str();
        }

        // Describes only the source identities the snapshot actually carries.
        // There is no separate source-manifest record, so this is derived from the
        // snapshot itself and is "[]" when it references nothing.
        std::string SerializePlanSourceManifest(PlanContextSnapshot const& snap)
        {
            std::vector<std::pair<std::string, std::string>> sources;
            auto add = [&sources](char const* kind, std::string const& id) {
                if (!id.empty()) sources.emplace_back(kind, id);
            };
            add("graph", snap.graphDigest);
            for (auto const& id : snap.requirementIds) add("requirement", id);
            for (auto const& id : snap.decisionIds) add("decision", id);
            for (auto const& digest : snap.taskContractDigests) add("task-contract", digest);

            std::string out = "[";
            for (std::size_t i = 0; i < sources.size(); ++i)
            {
                if (i > 0) out += ",";
                out += "{\"kind\":" + JsonQuote(sources[i].first) +
                       ",\"id\":" + JsonQuote(sources[i].second) + "}";
            }
            out += "]";
            return out;
        }

        bool IsCurrentSnapshotState(std::string const& state)
        {
            return state == "FROZEN" || state == "DELIVERED" || state == "APPLIED";
        }

        bool IsRequiredCliKey(std::string const& cliKey)
        {
            return cliKey == "hermes" || cliKey == "kilo-code" || cliKey == "claude-code";
        }

        bool RequiredApplicationIdentityPresent(ContextApplicationRequest const& request)
        {
            return !request.barrierId.empty() && !request.snapshotId.empty() &&
                   !request.projectId.empty() && !request.contextDigest.empty() &&
                   IsRequiredCliKey(request.cliKey) && !request.sessionId.empty();
        }

        std::string HexEncode(unsigned char const* bytes, std::size_t count)
        {
            static char const kHex[] = "0123456789abcdef";
            std::string out;
            out.reserve(count * 2);
            for (std::size_t i = 0; i < count; ++i)
            {
                out.push_back(kHex[bytes[i] >> 4]);
                out.push_back(kHex[bytes[i] & 0x0F]);
            }
            return out;
        }

        // The exact record hashed as the evidence digest. It contains only what
        // was observed: the baseline the controller held, the CLI's echo (or the
        // absence of one) and the resulting state. Nothing is inferred into it.
        std::string SerializeEvidenceForDigest(
            PlanApplicationEvidenceSubmission const& s, std::string const& state)
        {
            std::ostringstream os;
            os << "{"
               << "\"approvedEpoch\":" << s.approvedEpoch << ","
               << "\"barrierId\":" << JsonQuote(s.barrierId) << ","
               << "\"cliKey\":" << JsonQuote(s.cliKey) << ","
               << "\"contextDigest\":" << JsonQuote(s.contextDigest) << ","
               << "\"echo\":{"
               << "\"barrierId\":" << JsonQuote(s.echo.barrierId) << ","
               << "\"contextDigest\":" << JsonQuote(s.echo.contextDigest) << ","
               << "\"epoch\":" << JsonQuote(s.echo.epoch) << ","
               << "\"graphRevision\":" << JsonQuote(s.echo.graphRevision) << ","
               << "\"missing\":" << SerializeStringArray(s.echo.missing) << ","
               << "\"nonce\":" << JsonQuote(s.echo.nonce) << ","
               << "\"planDigest\":" << JsonQuote(s.echo.planDigest) << ","
               << "\"rejected\":" << SerializeStringArray(s.echo.rejected) << ","
               << "\"sentinelAmbiguous\":" << (s.echo.sentinelAmbiguous ? "true" : "false") << ","
               << "\"sentinelPresent\":" << (s.echo.sentinelPresent ? "true" : "false")
               << "},"
               << "\"expectedNonce\":" << JsonQuote(s.expectedNonce) << ","
               << "\"graphRevision\":" << s.graphRevision << ","
               << "\"planDigest\":" << JsonQuote(s.planDigest) << ","
               << "\"projectId\":" << JsonQuote(s.projectId) << ","
               << "\"receiptState\":" << JsonQuote(state) << ","
               << "\"requestId\":" << JsonQuote(s.requestId) << ","
               << "\"sessionId\":" << JsonQuote(s.sessionId) << ","
               << "\"snapshotDigest\":" << JsonQuote(s.snapshotDigest) << ","
               << "\"turnSucceeded\":" << (s.turnSucceeded ? "true" : "false")
               << "}";
            return os.str();
        }
    }

    ContextSynchronizer::ContextSynchronizer(IContextSynchronizerStore& store)
        : store_(store)
    {
    }

    namespace
    {
        // UNKNOWN < PARTIAL < COMPLETE. An unregistered label ranks as UNKNOWN, so a
        // caller can never widen coverage by supplying a string the policy does not
        // know.
        int CoverageRank(std::string const& label)
        {
            if (label == "COMPLETE") return 2;
            if (label == "PARTIAL") return 1;
            return 0;
        }

        std::string NormalizeCoverageLabel(std::string const& label)
        {
            return CoverageRank(label) > 0 ? label : std::string("UNKNOWN");
        }

        bool CanonicalJsonOrFalse(std::string const& raw, std::string& out)
        {
            auto const result = mayasaba::canonical::Canonicalize(raw);
            if (!result.ok()) return false;
            out = result.bytes;
            return true;
        }

        bool HasEmptyOrDuplicateIdentity(std::vector<std::string> const& ids)
        {
            std::set<std::string> seen;
            for (auto const& id : ids)
            {
                if (id.empty() || !seen.insert(id).second) return true;
            }
            return false;
        }
    }

    SnapshotCoverage EvaluateSnapshotCoverage(PlanContextSnapshot const& snapshot)
    {
        SnapshotCoverage out;

        std::string manifest;
        if (!CanonicalJsonOrFalse(snapshot.sourceManifestJson, manifest))
        {
            out.reasonEn = "The source manifest is missing or not valid JSON; coverage is unknown.";
            return out;
        }
        std::string omitted;
        if (!CanonicalJsonOrFalse(snapshot.omittedDependenciesJson, omitted))
        {
            out.reasonEn = "The omitted-dependency record is not valid JSON; coverage is unknown.";
            return out;
        }
        if (omitted != "[]")
        {
            out.label = "PARTIAL";
            out.reasonEn = "Dependencies were omitted from this context.";
            return out;
        }
        if (manifest == "[]")
        {
            out.reasonEn = "The source manifest records no sources; absence is not complete coverage.";
            return out;
        }

        // The reference identities are carried only while the record is fresh: the
        // SQLite projection stores the digest payload, the manifest and the label,
        // but not the individual reference fields. When they are present, compare
        // the manifest against them exactly - a manifest that lists fewer or
        // different sources than the snapshot uses is not complete coverage,
        // however well-formed it is. When they are absent, only the evidence that
        // was persisted can be validated, and that limit is stated rather than
        // papered over.
        bool const carriesReferences = !snapshot.graphDigest.empty() ||
            !snapshot.requirementIds.empty() || !snapshot.decisionIds.empty() ||
            !snapshot.taskContractDigests.empty();
        if (carriesReferences)
        {
            std::string expected;
            if (!CanonicalJsonOrFalse(SerializePlanSourceManifest(snapshot), expected))
            {
                out.reasonEn = "The expected source manifest could not be derived; coverage is unknown.";
                return out;
            }
            if (manifest != expected)
            {
                out.label = "PARTIAL";
                out.reasonEn = "The source manifest does not match the sources this snapshot references.";
                return out;
            }
            if (HasEmptyOrDuplicateIdentity(snapshot.requirementIds) ||
                HasEmptyOrDuplicateIdentity(snapshot.decisionIds) ||
                HasEmptyOrDuplicateIdentity(snapshot.taskContractDigests))
            {
                out.label = "PARTIAL";
                out.reasonEn = "The snapshot carries an empty or duplicate source identity.";
                return out;
            }
            if (snapshot.graphDigest.empty())
            {
                out.label = "PARTIAL";
                out.reasonEn = "The snapshot names no graph digest.";
                return out;
            }
            if (snapshot.taskContractDigests.empty())
            {
                out.label = "PARTIAL";
                out.reasonEn = "The snapshot references no task contracts.";
                return out;
            }
        }

        out.label = "COMPLETE";
        out.reasonEn = "The source manifest is well-formed and non-empty with no omitted dependency.";
        return out;
    }

    std::optional<std::string> ContextSynchronizer::ComputeSnapshotDigest(
        PlanContextSnapshot const& snapshot)
    {
        return ComputeJcsSha256(SerializePlanSnapshotForDigest(snapshot));
    }

    ContextSnapshotRegistration ContextSynchronizer::RegisterSnapshot(
        PlanContextSnapshot snapshot)
    {
        ContextSnapshotRegistration res;
        if (snapshot.projectId.empty())
        {
            res.errorCode = "SCHEMA_INVALID";
            res.messageEn = "Context snapshot requires a project id.";
            return res;
        }

        if (snapshot.snapshotId.empty()) snapshot.snapshotId = NewUuid();
        if (snapshot.createdAtUtc.empty()) snapshot.createdAtUtc = UtcTimestampNow();
        if (snapshot.updatedAtUtc.empty()) snapshot.updatedAtUtc = snapshot.createdAtUtc;
        if (snapshot.state.empty()) snapshot.state = "FROZEN";
        if (snapshot.purpose.empty()) snapshot.purpose = "TURN";

        auto const digest = ComputeSnapshotDigest(snapshot);
        if (!digest)
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = "Failed to compute the canonical context snapshot digest.";
            return res;
        }
        snapshot.contextDigest = *digest;
        snapshot.canonicalPayload = SerializePlanSnapshotForDigest(snapshot);
        snapshot.sourceManifestJson = SerializePlanSourceManifest(snapshot);

        // Coverage is derived, never assumed, and it is derived from the manifest
        // that will actually be stored. A caller may be more conservative than the
        // manifest proves (a source it knows is unobserved), but it can never widen
        // coverage past what the validated manifest supports.
        auto const derivedCoverage = EvaluateSnapshotCoverage(snapshot);
        std::string const requestedCoverage = NormalizeCoverageLabel(snapshot.coverageResult);
        snapshot.coverageResult =
            !snapshot.coverageResult.empty() &&
                    CoverageRank(requestedCoverage) < CoverageRank(derivedCoverage.label)
                ? requestedCoverage
                : derivedCoverage.label;

        try
        {
            if (auto existing = store_.LoadContextSnapshotByDigest(
                    snapshot.projectId, snapshot.approvedEpoch, snapshot.contextDigest))
            {
                if (existing->coverageResult != snapshot.coverageResult ||
                    existing->purpose != snapshot.purpose)
                {
                    res.errorCode = "CONTEXT_IDENTITY_CONFLICT";
                    res.messageEn =
                        "A snapshot with this digest exists under a different coverage or purpose; "
                        "it is not reused.";
                    return res;
                }
                res.ok = true;
                res.duplicate = true;
                res.value = *existing;
                res.messageEn = "Context snapshot already registered for this digest.";
                return res;
            }

            // The next version is derived from the owning records, exactly as the
            // previous inline registration did. It is never guessed from the request.
            std::uint64_t nextVersion = 1;
            bool firstForEpoch = true;
            for (auto const& existing : store_.LoadContextSnapshots(snapshot.projectId))
            {
                if (existing.approvedEpoch != snapshot.approvedEpoch) continue;
                std::uint64_t const candidate = existing.contextVersion + 1;
                nextVersion = firstForEpoch ? candidate : (std::max)(nextVersion, candidate);
                firstForEpoch = false;
            }
            snapshot.contextVersion = nextVersion;

            std::string err;
            if (!store_.CreateContextSnapshot(snapshot, err))
            {
                res.errorCode = "INTERNAL_ERROR";
                res.messageEn = err;
                return res;
            }
        }
        catch (std::exception const& ex)
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = ex.what();
            return res;
        }

        res.ok = true;
        res.value = std::move(snapshot);
        res.messageEn = "Immutable context snapshot registered.";
        return res;
    }

    ContextApplicationResult ContextSynchronizer::RecordApplication(
        ContextApplicationRequest const& request)
    {
        ContextApplicationResult res;
        if (!RequiredApplicationIdentityPresent(request))
        {
            res.errorCode = "SCHEMA_INVALID";
            res.messageEn =
                "Context application requires barrier, snapshot, project, digest, CLI and session identity.";
            return res;
        }

        std::optional<PlanContextSnapshot> snapshot;
        std::optional<PlanContextSnapshot> byDigest;
        try
        {
            snapshot = store_.LoadContextSnapshot(request.snapshotId);
            if (snapshot)
                byDigest = store_.LoadContextSnapshotByDigest(
                    request.projectId, request.approvedEpoch, request.contextDigest);
        }
        catch (std::exception const& ex)
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = ex.what();
            return res;
        }
        if (!snapshot)
        {
            res.errorCode = "STALE_CONTEXT";
            res.messageEn = "Context snapshot is not registered; the application cannot be recorded.";
            return res;
        }
        if (snapshot->projectId != request.projectId ||
            snapshot->approvedEpoch != request.approvedEpoch ||
            snapshot->contextDigest != request.contextDigest)
        {
            res.errorCode = "STALE_CONTEXT";
            res.messageEn =
                "Context application does not match the registered project, epoch and digest.";
            return res;
        }
        if (!IsCurrentSnapshotState(snapshot->state))
        {
            res.errorCode = "STALE_CONTEXT";
            res.messageEn =
                "Context snapshot state '" + snapshot->state + "' is not current; application refused.";
            return res;
        }
        if (!byDigest || byDigest->snapshotId != snapshot->snapshotId)
        {
            res.errorCode = "STALE_CONTEXT";
            res.messageEn =
                "Context digest no longer resolves to the addressed snapshot; application refused.";
            return res;
        }

        PlanContextApplication application;
        application.applicationId =
            request.barrierId + ":" + request.cliKey + ":" + request.sessionId;
        application.snapshotId = request.snapshotId;
        application.projectId = request.projectId;
        application.approvedEpoch = request.approvedEpoch;
        application.contextDigest = request.contextDigest;
        application.cliKey = request.cliKey;
        application.sessionId = request.sessionId;
        application.state = "APPLIED";
        application.envelopeId = request.envelopeId;
        application.observationMethod = request.observationMethod;
        application.appliedAtUtc =
            request.appliedAtUtc.empty() ? UtcTimestampNow() : request.appliedAtUtc;
        application.updatedAtUtc = application.appliedAtUtc;

        try
        {
            std::string err;
            if (!store_.SaveContextApplication(application, err))
            {
                res.errorCode = "INTERNAL_ERROR";
                res.messageEn = err;
                return res;
            }
        }
        catch (std::exception const& ex)
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = ex.what();
            return res;
        }

        res.ok = true;
        res.value = std::move(application);
        res.messageEn = "Verified context application recorded.";
        return res;
    }

    ContextBarrierQuery ContextSynchronizer::EvaluateBarrier(
        std::string const& projectId, std::uint64_t approvedEpoch,
        std::string const& contextDigest) const
    {
        ContextBarrierQuery query;
        try
        {
            query = store_.QueryContextBarrier(projectId, approvedEpoch, contextDigest);
        }
        catch (std::exception const& ex)
        {
            query.queried = false;
            query.allApplied = false;
            query.reasonEn = ex.what();
            return query;
        }

        if (!query.queried)
        {
            query.allApplied = false;
            if (query.reasonEn.empty())
                query.reasonEn = "The owning context barrier could not be evaluated.";
            return query;
        }

        // A stored COMPLETE label is not proof: re-derive coverage from the stored
        // manifest so a malformed, missing or mismatched manifest blocks the gate
        // even when the label says COMPLETE.
        if (query.snapshotFound && query.completeCoverage)
        {
            try
            {
                auto const snapshot = store_.LoadContextSnapshotByDigest(
                    projectId, approvedEpoch, contextDigest);
                if (!snapshot.has_value())
                {
                    query.completeCoverage = false;
                    query.reasonEn =
                        "The context snapshot could not be reloaded to validate its coverage.";
                }
                else
                {
                    auto const derived = EvaluateSnapshotCoverage(*snapshot);
                    if (derived.label != "COMPLETE")
                    {
                        query.completeCoverage = false;
                        query.reasonEn =
                            "Stored coverage is COMPLETE but the source manifest does not prove it: " +
                            derived.reasonEn;
                    }
                }
            }
            catch (std::exception const& ex)
            {
                query.completeCoverage = false;
                query.reasonEn = std::string("Coverage could not be validated: ") + ex.what();
            }
        }

        bool const verifiablyReady =
            query.snapshotFound && query.snapshotValid && query.completeCoverage &&
            query.missingOrStaleClis.empty() && query.allApplied;
        query.allApplied = verifiablyReady;
        if (!verifiablyReady && query.reasonEn.empty())
            query.reasonEn = "The owning context barrier is not verifiably satisfied.";
        return query;
    }

    bool ContextSynchronizer::AllThreeApplied(
        std::string const& projectId, std::uint64_t approvedEpoch,
        std::string const& contextDigest) const
    {
        auto const query = EvaluateBarrier(projectId, approvedEpoch, contextDigest);
        if (!query.queried || !query.allApplied) return false;
        try
        {
            return store_.AllThreeContextApplied(projectId, approvedEpoch, contextDigest);
        }
        catch (std::exception const&)
        {
            return false;
        }
    }

    ContextInvalidationResult ContextSynchronizer::InvalidateForEpochOrPlanChange(
        std::string const& projectId, std::optional<std::uint64_t> approvedEpoch,
        std::string const& reasonEn)
    {
        if (projectId.empty())
        {
            ContextInvalidationResult refused;
            refused.errorEn = "A project id is required to invalidate context records.";
            return refused;
        }
        try
        {
            ContextInvalidationResult result =
                store_.InvalidateProjectContexts(projectId, approvedEpoch, reasonEn);
            if (!result.ok && result.errorEn.empty())
                result.errorEn = "Context invalidation failed without a reported cause.";
            return result;
        }
        catch (std::exception const& ex)
        {
            ContextInvalidationResult failed;
            failed.ok = false;
            failed.errorEn = ex.what();
            return failed;
        }
    }

    std::optional<PlanContextSnapshot> ContextSynchronizer::LoadSnapshot(
        std::string const& snapshotId) const
    {
        return store_.LoadContextSnapshot(snapshotId);
    }

    std::optional<PlanContextSnapshot> ContextSynchronizer::LoadSnapshotByDigest(
        std::string const& projectId, std::uint64_t approvedEpoch,
        std::string const& contextDigest) const
    {
        return store_.LoadContextSnapshotByDigest(projectId, approvedEpoch, contextDigest);
    }

    std::vector<PlanContextSnapshot> ContextSynchronizer::LoadSnapshots(
        std::string const& projectId) const
    {
        return store_.LoadContextSnapshots(projectId);
    }

    std::vector<PlanContextApplication> ContextSynchronizer::LoadApplications(
        std::string const& snapshotId) const
    {
        return store_.LoadContextApplicationsForSnapshot(snapshotId);
    }

    // ----------------------------------------------------------------------
    // Nonce-bound plan application evidence
    // ----------------------------------------------------------------------

    std::string ContextSynchronizer::GenerateApplicationNonce()
    {
        unsigned char bytes[32]{};
        if (BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
            return {};
        return HexEncode(bytes, sizeof(bytes));
    }

    ApplicationNonceResult ContextSynchronizer::IssueApplicationNonce(
        ApplicationNonceRequest const& request)
    {
        ApplicationNonceResult res;
        if (request.barrierId.empty() || request.projectId.empty() ||
            !IsRequiredCliKey(request.cliKey) || request.sessionId.empty() ||
            request.planDigest.empty() || request.contextDigest.empty() ||
            request.snapshotDigest.empty())
        {
            res.errorCode = "SCHEMA_INVALID";
            res.messageEn =
                "Application nonce requires barrier, project, CLI, session, plan, context and snapshot identity.";
            return res;
        }

        ApplicationNonce nonce;
        nonce.nonce = GenerateApplicationNonce();
        if (nonce.nonce.empty())
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn =
                "The controller could not obtain cryptographic randomness for the application nonce.";
            return res;
        }
        nonce.barrierId = request.barrierId;
        nonce.projectId = request.projectId;
        nonce.requestId = request.requestId;
        nonce.cliKey = request.cliKey;
        nonce.sessionId = request.sessionId;
        nonce.approvedEpoch = request.approvedEpoch;
        nonce.graphRevision = request.graphRevision;
        nonce.planDigest = request.planDigest;
        nonce.contextDigest = request.contextDigest;
        nonce.snapshotDigest = request.snapshotDigest;
        nonce.state = "ISSUED";
        nonce.issuedAtUtc = UtcTimestampNow();

        try
        {
            std::string err;
            if (!store_.CreateApplicationNonce(nonce, err))
            {
                res.errorCode = "INTERNAL_ERROR";
                res.messageEn = err.empty()
                    ? "The application nonce could not be persisted; the CLI was not challenged."
                    : err;
                return res;
            }
        }
        catch (std::exception const& ex)
        {
            res.errorCode = "INTERNAL_ERROR";
            res.messageEn = ex.what();
            return res;
        }

        res.ok = true;
        res.value = std::move(nonce);
        res.messageEn = "Single-use plan application nonce issued and durably persisted.";
        return res;
    }

    PlanApplicationEvidenceOutcome ContextSynchronizer::VerifyAndConsumeApplicationEvidence(
        PlanApplicationEvidenceSubmission const& submission)
    {
        PlanApplicationEvidenceOutcome out;
        if (submission.expectedNonce.empty() || submission.barrierId.empty() ||
            submission.projectId.empty() || !IsRequiredCliKey(submission.cliKey) ||
            submission.sessionId.empty() || submission.planDigest.empty() ||
            submission.contextDigest.empty() || submission.snapshotDigest.empty())
        {
            out.errorCode = "SCHEMA_INVALID";
            out.reasonEn = "Plan application evidence is missing required identity fields.";
            return out;
        }

        // The state is decided only from what was observed. Every shortfall keeps
        // the nonce from satisfying the barrier.
        std::string state;
        std::string reason;
        std::string basis;
        if (!submission.turnSucceeded)
        {
            state = "BLOCKED";
            reason = "The CLI turn did not complete successfully; no plan application is claimed.";
            basis = "controller-invoked headless turn did not report success";
        }
        else if (!submission.echo.sentinelPresent)
        {
            state = "ACK_ONLY";
            reason = submission.echo.sentinelAmbiguous
                ? "More than one plan-application sentinel line was present; the result is ambiguous and ACK-only."
                : "No machine-readable plan-application sentinel was present; the result is ACK-only.";
            basis = submission.echo.sentinelAmbiguous
                ? "controller-invoked headless turn succeeded; multiple sentinel lines; ambiguous; ACK-only"
                : "controller-invoked headless turn succeeded; no sentinel line; ACK-only";
        }
        else if (submission.echo.nonce != submission.expectedNonce)
        {
            state = "BLOCKED";
            reason = "The sentinel nonce does not match the issued nonce; the evidence is not for this challenge.";
            basis = "controller-invoked headless turn succeeded; sentinel nonce mismatch";
        }
        else if (submission.echo.barrierId != submission.barrierId)
        {
            state = "BLOCKED";
            reason = "The sentinel barrier id does not match the current barrier.";
            basis = "controller-invoked headless turn succeeded; sentinel barrierId mismatch";
        }
        else if (submission.echo.epoch != std::to_string(submission.approvedEpoch))
        {
            state = "BLOCKED";
            reason = "The sentinel epoch does not match the current approved epoch.";
            basis = "controller-invoked headless turn succeeded; sentinel epoch mismatch";
        }
        else if (submission.echo.graphRevision != std::to_string(submission.graphRevision))
        {
            state = "BLOCKED";
            reason = "The sentinel graph revision does not match the current graph revision.";
            basis = "controller-invoked headless turn succeeded; sentinel graphRevision mismatch";
        }
        else if (submission.echo.planDigest != submission.planDigest)
        {
            state = "BLOCKED";
            reason = "The sentinel plan digest does not match the authorized plan.";
            basis = "controller-invoked headless turn succeeded; sentinel planDigest mismatch";
        }
        else if (submission.echo.contextDigest != submission.contextDigest)
        {
            state = "BLOCKED";
            reason = "The sentinel context digest does not match the synchronized context.";
            basis = "controller-invoked headless turn succeeded; sentinel contextDigest mismatch";
        }
        else if (!submission.echo.missing.empty() || !submission.echo.rejected.empty())
        {
            state = "BLOCKED";
            reason = "The CLI reported missing or rejected plan references.";
            basis = "controller-invoked headless turn succeeded; sentinel reported missing/rejected references";
        }
        else
        {
            state = "APPLIED";
            reason.clear();
            basis =
                "controller-invoked headless turn succeeded; exactly one sentinel line parsed; "
                "nonce ISSUED and matched every bound identifier; echoed identifiers matched the barrier; "
                "missing=[] rejected=[]; the echo is verified against the challenge, not an "
                "independently observed filesystem effect";
        }

        auto const digest = ComputeJcsSha256(SerializeEvidenceForDigest(submission, state));
        if (!digest)
        {
            out.errorCode = "INTERNAL_ERROR";
            out.reasonEn = "The evidence could not be canonicalized, so no receipt was recorded.";
            return out;
        }

        ApplicationReceipt receipt;
        receipt.receiptId = NewUuid();
        receipt.barrierId = submission.barrierId;
        receipt.projectId = submission.projectId;
        receipt.requestId = submission.requestId;
        receipt.cliKey = submission.cliKey;
        receipt.sessionId = submission.sessionId;
        receipt.approvedEpoch = submission.approvedEpoch;
        receipt.graphRevision = submission.graphRevision;
        receipt.planDigest = submission.planDigest;
        receipt.contextDigest = submission.contextDigest;
        receipt.snapshotDigest = submission.snapshotDigest;
        receipt.nonce = submission.expectedNonce;
        receipt.receiptState = state;
        receipt.observationMethod = basis;
        receipt.evidenceDigest = *digest;
        receipt.failureReasonEn = state == "APPLIED" ? std::string{} : reason;
        receipt.appliedAtUtc =
            submission.appliedAtUtc.empty() ? UtcTimestampNow() : submission.appliedAtUtc;

        ApplicationNonce expected;
        expected.nonce = submission.expectedNonce;
        expected.barrierId = submission.barrierId;
        expected.projectId = submission.projectId;
        expected.requestId = submission.requestId;
        expected.cliKey = submission.cliKey;
        expected.sessionId = submission.sessionId;
        expected.approvedEpoch = submission.approvedEpoch;
        expected.graphRevision = submission.graphRevision;
        expected.planDigest = submission.planDigest;
        expected.contextDigest = submission.contextDigest;
        expected.snapshotDigest = submission.snapshotDigest;

        ApplicationEvidenceStoreResult stored;
        try
        {
            std::string err;
            stored = store_.RecordApplicationEvidence(expected, receipt, err);
            if (!stored.ok && stored.reasonEn.empty())
                stored.reasonEn = err.empty() ? "The application evidence was not recorded." : err;
        }
        catch (std::exception const& ex)
        {
            out.errorCode = "INTERNAL_ERROR";
            out.reasonEn = ex.what();
            return out;
        }

        out.ok = stored.ok;
        out.duplicate = stored.duplicate;
        out.replayed = stored.replayed;
        out.errorCode = stored.errorCode;
        out.receiptId = stored.receipt ? stored.receipt->receiptId : receipt.receiptId;
        out.receiptState = stored.receipt ? stored.receipt->receiptState
                                         : (stored.ok ? state : "BLOCKED");
        out.evidenceDigest = stored.receipt ? stored.receipt->evidenceDigest : *digest;
        out.observationMethod = stored.receipt ? stored.receipt->observationMethod : basis;
        out.applied = stored.ok && out.receiptState == "APPLIED";
        out.ackOnly = stored.ok && out.receiptState == "ACK_ONLY";
        out.reasonEn = stored.ok
            ? (out.ackOnly && stored.receipt ? stored.receipt->failureReasonEn : reason)
            : stored.reasonEn;
        if (out.replayed)
            out.reasonEn = "The nonce was already consumed; the original receipt is linked and no second application is created.";
        return out;
    }

    ApplicationBarrierQuery ContextSynchronizer::QueryApplicationBarrier(
        ApplicationBarrierBaseline const& baseline) const
    {
        ApplicationBarrierQuery out;
        if (baseline.barrierId.empty())
        {
            out.queried = false;
            out.reasonEn = "A barrier id is required to evaluate plan application receipts.";
            return out;
        }

        std::vector<ApplicationReceipt> receipts;
        try
        {
            receipts = store_.LoadApplicationReceipts(baseline.barrierId);
            out.receiptCount = receipts.size();
        }
        catch (std::exception const& ex)
        {
            out.queried = false;
            out.reasonEn = ex.what();
            return out;
        }

        for (std::size_t i = 0; i < baseline.cliKeys.size(); ++i)
        {
            bool matched = false;
            for (auto const& r : receipts)
            {
                if (r.receiptState != "APPLIED") continue;
                if (r.cliKey != baseline.cliKeys[i]) continue;
                if (r.barrierId != baseline.barrierId) continue;
                if (r.approvedEpoch != baseline.approvedEpoch) continue;
                if (r.graphRevision != baseline.graphRevision) continue;
                if (r.planDigest != baseline.planDigest) continue;
                if (r.contextDigest != baseline.contextDigest) continue;
                if (r.snapshotDigest != baseline.snapshotDigest) continue;
                if (!baseline.sessionIds[i].empty() && r.sessionId != baseline.sessionIds[i]) continue;
                matched = true;
                break;
            }
            if (!matched) out.missingOrStaleClis.push_back(baseline.cliKeys[i]);
        }

        out.allApplied = out.missingOrStaleClis.empty();
        if (out.allApplied)
        {
            out.reasonEn = "All three CLIs hold current controller-issued APPLIED receipts for this barrier.";
        }
        else
        {
            out.reasonEn = "No current APPLIED receipt for:";
            for (auto const& cli : out.missingOrStaleClis) out.reasonEn += " " + cli;
            out.reasonEn += ".";
        }
        return out;
    }
}
