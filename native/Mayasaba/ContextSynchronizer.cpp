#include "ContextSynchronizer.h"

#include "CanonicalJson.h"
#include "NativeIds.h"
#include "Sha256Hex.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <exception>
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
    }

    ContextSynchronizer::ContextSynchronizer(IContextSynchronizerStore& store)
        : store_(store)
    {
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
        if (snapshot.coverageResult.empty()) snapshot.coverageResult = "COMPLETE";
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
}
