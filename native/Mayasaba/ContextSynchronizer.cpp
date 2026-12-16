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

        // One source reference as it appears in canonical bytes: the kind and
        // the identity are raw JSON string tokens, including their quotes. No
        // token is ever decoded, so two identities compare equal only when
        // their canonical spelling is byte-identical and no Unicode
        // normalization can occur between recording and checking them.
        struct ContextSourceIdentity
        {
            std::string kind;
            std::string id;
        };

        bool operator==(ContextSourceIdentity const& a, ContextSourceIdentity const& b)
        {
            return a.kind == b.kind && a.id == b.id;
        }

        bool operator<(ContextSourceIdentity const& a, ContextSourceIdentity const& b)
        {
            return a.kind != b.kind ? a.kind < b.kind : a.id < b.id;
        }

        // Reads one JSON string token without decoding it. Escapes are checked
        // so a malformed token is refused rather than captured past its end.
        bool ReadRawJsonString(std::string_view text, std::size_t& pos, std::string& rawOut)
        {
            if (pos >= text.size() || text[pos] != '"') return false;
            std::size_t const start = pos;
            ++pos;
            while (pos < text.size())
            {
                char const ch = text[pos];
                if (ch == '"')
                {
                    ++pos;
                    rawOut.assign(text.data() + start, pos - start);
                    return true;
                }
                if (static_cast<unsigned char>(ch) < 0x20) return false;
                if (ch != '\\')
                {
                    ++pos;
                    continue;
                }
                ++pos;
                if (pos >= text.size()) return false;
                char const esc = text[pos];
                if (esc == '"' || esc == '\\' || esc == '/' || esc == 'b' ||
                    esc == 'f' || esc == 'n' || esc == 'r' || esc == 't')
                {
                    ++pos;
                    continue;
                }
                if (esc != 'u' || pos + 4 >= text.size()) return false;
                for (std::size_t i = 1; i <= 4; ++i)
                {
                    char const hex = text[pos + i];
                    bool const isHex = (hex >= '0' && hex <= '9') ||
                        (hex >= 'a' && hex <= 'f') || (hex >= 'A' && hex <= 'F');
                    if (!isHex) return false;
                }
                pos += 5;
            }
            return false;
        }

        void SkipJsonWhitespace(std::string_view text, std::size_t& pos)
        {
            while (pos < text.size() &&
                   (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\n' ||
                    text[pos] == '\r'))
                ++pos;
        }

        bool ReadRawJsonStringArray(
            std::string_view text, std::size_t& pos, std::vector<std::string>& out)
        {
            if (pos >= text.size() || text[pos] != '[') return false;
            ++pos;
            SkipJsonWhitespace(text, pos);
            if (pos < text.size() && text[pos] == ']')
            {
                ++pos;
                return true;
            }
            while (true)
            {
                std::string token;
                if (!ReadRawJsonString(text, pos, token)) return false;
                out.push_back(std::move(token));
                SkipJsonWhitespace(text, pos);
                if (pos >= text.size()) return false;
                if (text[pos] == ',')
                {
                    ++pos;
                    SkipJsonWhitespace(text, pos);
                    continue;
                }
                if (text[pos] == ']')
                {
                    ++pos;
                    return true;
                }
                return false;
            }
        }

        bool IsKnownSourceKind(std::string const& rawKind)
        {
            return rawKind == JsonQuote("graph") || rawKind == JsonQuote("requirement") ||
                rawKind == JsonQuote("decision") || rawKind == JsonQuote("task-contract");
        }

        // The source manifest is a JSON array of flat {"id": string, "kind":
        // string} objects. This is a schema-bounded reader for exactly that
        // shape, not a general JSON parser: an unknown or repeated member, a
        // non-string value or trailing bytes is refused.
        bool ParseCanonicalSourceManifest(
            std::string const& canonical, std::vector<ContextSourceIdentity>& out)
        {
            std::string_view const text{ canonical };
            std::size_t pos = 0;
            SkipJsonWhitespace(text, pos);
            if (pos >= text.size() || text[pos] != '[') return false;
            ++pos;
            SkipJsonWhitespace(text, pos);
            if (pos < text.size() && text[pos] == ']')
            {
                ++pos;
                SkipJsonWhitespace(text, pos);
                return pos == text.size();
            }
            while (true)
            {
                SkipJsonWhitespace(text, pos);
                if (pos >= text.size() || text[pos] != '{') return false;
                ++pos;
                ContextSourceIdentity source;
                bool haveId = false;
                bool haveKind = false;
                while (true)
                {
                    SkipJsonWhitespace(text, pos);
                    std::string key;
                    if (!ReadRawJsonString(text, pos, key)) return false;
                    SkipJsonWhitespace(text, pos);
                    if (pos >= text.size() || text[pos] != ':') return false;
                    ++pos;
                    SkipJsonWhitespace(text, pos);
                    std::string value;
                    if (!ReadRawJsonString(text, pos, value)) return false;
                    if (key == JsonQuote("id") && !haveId)
                    {
                        source.id = std::move(value);
                        haveId = true;
                    }
                    else if (key == JsonQuote("kind") && !haveKind)
                    {
                        source.kind = std::move(value);
                        haveKind = true;
                    }
                    else
                    {
                        return false;
                    }
                    SkipJsonWhitespace(text, pos);
                    if (pos >= text.size()) return false;
                    if (text[pos] == ',')
                    {
                        ++pos;
                        continue;
                    }
                    if (text[pos] == '}')
                    {
                        ++pos;
                        break;
                    }
                    return false;
                }
                if (!haveId || !haveKind) return false;
                out.push_back(std::move(source));
                SkipJsonWhitespace(text, pos);
                if (pos >= text.size()) return false;
                if (text[pos] == ',')
                {
                    ++pos;
                    continue;
                }
                if (text[pos] == ']')
                {
                    ++pos;
                    SkipJsonWhitespace(text, pos);
                    return pos == text.size();
                }
                return false;
            }
        }

        struct ContextPayloadReferences
        {
            std::string projectId;
            std::string approvedEpoch;
            std::string graphRevision;
            std::vector<ContextSourceIdentity> sources;
        };

        bool ReadOnceString(
            std::string_view text, std::size_t& pos, bool& seen, std::string& target)
        {
            if (seen) return false;
            if (!ReadRawJsonString(text, pos, target)) return false;
            seen = true;
            return true;
        }

        bool ReadOnceStringArray(
            std::string_view text, std::size_t& pos, bool& seen, std::vector<std::string>& target)
        {
            if (seen) return false;
            if (!ReadRawJsonStringArray(text, pos, target)) return false;
            seen = true;
            return true;
        }

        // The controller's one snapshot serialization, read back field by field.
        // It is schema-bounded on purpose: every member is one of the nine the
        // serializer emits, exactly once, and any other shape is refused rather
        // than guessed at. Recovering the reference identities from these
        // digest-verified bytes is what lets a reloaded storage row be checked
        // against its manifest without storing a second copy of the identities.
        bool ParseCanonicalSnapshotPayload(
            std::string const& canonical, ContextPayloadReferences& out)
        {
            std::string_view const text{ canonical };
            std::size_t pos = 0;
            SkipJsonWhitespace(text, pos);
            if (pos >= text.size() || text[pos] != '{') return false;
            ++pos;

            bool haveSnapshotId = false;
            bool haveProjectId = false;
            bool haveRequestId = false;
            bool haveApprovedEpoch = false;
            bool haveGraphRevision = false;
            bool haveGraphDigest = false;
            bool haveRequirementIds = false;
            bool haveDecisionIds = false;
            bool haveTaskContracts = false;
            std::string ignored;
            std::string graphDigest;
            std::vector<std::string> requirementIds;
            std::vector<std::string> decisionIds;
            std::vector<std::string> taskContractDigests;

            while (true)
            {
                SkipJsonWhitespace(text, pos);
                std::string key;
                if (!ReadRawJsonString(text, pos, key)) return false;
                SkipJsonWhitespace(text, pos);
                if (pos >= text.size() || text[pos] != ':') return false;
                ++pos;
                SkipJsonWhitespace(text, pos);

                bool memberOk = false;
                if (key == JsonQuote("snapshot_id"))
                    memberOk = ReadOnceString(text, pos, haveSnapshotId, ignored);
                else if (key == JsonQuote("project_id"))
                    memberOk = ReadOnceString(text, pos, haveProjectId, out.projectId);
                else if (key == JsonQuote("request_id"))
                    memberOk = ReadOnceString(text, pos, haveRequestId, ignored);
                else if (key == JsonQuote("approved_epoch"))
                    memberOk = ReadOnceString(text, pos, haveApprovedEpoch, out.approvedEpoch);
                else if (key == JsonQuote("graph_revision"))
                    memberOk = ReadOnceString(text, pos, haveGraphRevision, out.graphRevision);
                else if (key == JsonQuote("graph_digest"))
                    memberOk = ReadOnceString(text, pos, haveGraphDigest, graphDigest);
                else if (key == JsonQuote("requirement_ids"))
                    memberOk = ReadOnceStringArray(
                        text, pos, haveRequirementIds, requirementIds);
                else if (key == JsonQuote("decision_ids"))
                    memberOk = ReadOnceStringArray(text, pos, haveDecisionIds, decisionIds);
                else if (key == JsonQuote("task_contract_digests"))
                    memberOk = ReadOnceStringArray(
                        text, pos, haveTaskContracts, taskContractDigests);
                if (!memberOk) return false;

                SkipJsonWhitespace(text, pos);
                if (pos >= text.size()) return false;
                if (text[pos] == ',')
                {
                    ++pos;
                    continue;
                }
                if (text[pos] == '}')
                {
                    ++pos;
                    break;
                }
                return false;
            }
            SkipJsonWhitespace(text, pos);
            if (pos != text.size()) return false;
            if (!haveSnapshotId || !haveProjectId || !haveRequestId || !haveApprovedEpoch ||
                !haveGraphRevision || !haveGraphDigest || !haveRequirementIds ||
                !haveDecisionIds || !haveTaskContracts)
            {
                return false;
            }

            out.sources.push_back({ JsonQuote("graph"), std::move(graphDigest) });
            for (auto& id : requirementIds)
                out.sources.push_back({ JsonQuote("requirement"), std::move(id) });
            for (auto& id : decisionIds)
                out.sources.push_back({ JsonQuote("decision"), std::move(id) });
            for (auto& id : taskContractDigests)
                out.sources.push_back({ JsonQuote("task-contract"), std::move(id) });
            return true;
        }

        std::vector<ContextSourceIdentity> SourcesFromSnapshotFields(
            PlanContextSnapshot const& snapshot)
        {
            std::vector<ContextSourceIdentity> sources;
            if (!snapshot.graphDigest.empty())
                sources.push_back({ JsonQuote("graph"), JsonQuote(snapshot.graphDigest) });
            for (auto const& id : snapshot.requirementIds)
                if (!id.empty()) sources.push_back({ JsonQuote("requirement"), JsonQuote(id) });
            for (auto const& id : snapshot.decisionIds)
                if (!id.empty()) sources.push_back({ JsonQuote("decision"), JsonQuote(id) });
            for (auto const& digest : snapshot.taskContractDigests)
                if (!digest.empty())
                    sources.push_back({ JsonQuote("task-contract"), JsonQuote(digest) });
            return sources;
        }

        std::vector<ContextSourceIdentity> SortedUniqueSources(
            std::vector<ContextSourceIdentity> values)
        {
            std::sort(values.begin(), values.end());
            values.erase(std::unique(values.begin(), values.end()), values.end());
            return values;
        }

        // The manifest describes a set of sources, so array order is not
        // identity: a reordered but equivalent manifest is equivalent.
        bool SameSourceSet(
            std::vector<ContextSourceIdentity> const& a,
            std::vector<ContextSourceIdentity> const& b)
        {
            return SortedUniqueSources(a) == SortedUniqueSources(b);
        }

        bool HasDuplicateSourceIdentity(std::vector<ContextSourceIdentity> const& sources)
        {
            return SortedUniqueSources(sources).size() != sources.size();
        }

        bool HasEmptySourceIdentity(std::vector<ContextSourceIdentity> const& sources)
        {
            return std::any_of(sources.begin(), sources.end(),
                [](ContextSourceIdentity const& source) { return source.id == JsonQuote(""); });
        }

        std::size_t CountSourceKind(
            std::vector<ContextSourceIdentity> const& sources, char const* kind)
        {
            std::string const rawKind = JsonQuote(kind);
            return static_cast<std::size_t>(std::count_if(
                sources.begin(), sources.end(),
                [&rawKind](ContextSourceIdentity const& source) {
                    return source.kind == rawKind;
                }));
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
        // No sources at all is no evidence, not weak evidence: UNKNOWN. An
        // absent or unreadable manifest and an empty one are the same fact.
        if (manifest == "[]")
        {
            out.reasonEn = "The source manifest records no sources; absence is not complete coverage.";
            return out;
        }

        // Shape is validated independently of whether the row carries its
        // reference fields. A manifest that canonicalizes is not a manifest:
        // 'null', '{}', '[1]' and objects without an id are all valid JSON and
        // none of them is a source list.
        std::vector<ContextSourceIdentity> manifestSources;
        if (!ParseCanonicalSourceManifest(manifest, manifestSources))
        {
            out.label = "PARTIAL";
            out.reasonEn = "The source manifest is not a list of {id, kind} source identities.";
            return out;
        }
        for (auto const& source : manifestSources)
        {
            if (!IsKnownSourceKind(source.kind))
            {
                out.label = "PARTIAL";
                out.reasonEn = "The source manifest names an unknown source kind.";
                return out;
            }
        }
        if (HasEmptySourceIdentity(manifestSources))
        {
            out.label = "PARTIAL";
            out.reasonEn = "The source manifest carries an empty source identity.";
            return out;
        }
        if (HasDuplicateSourceIdentity(manifestSources))
        {
            out.label = "PARTIAL";
            out.reasonEn = "The source manifest carries a duplicate source identity.";
            return out;
        }
        if (CountSourceKind(manifestSources, "graph") == 0)
        {
            out.label = "PARTIAL";
            out.reasonEn = "The source manifest names no graph.";
            return out;
        }
        if (CountSourceKind(manifestSources, "task-contract") == 0)
        {
            out.label = "PARTIAL";
            out.reasonEn = "The source manifest names no task contract.";
            return out;
        }

        // The reference identities are the check the manifest exists for. They
        // come from the record's own fields when it carries them, and otherwise
        // from the digest-verified canonical payload: a storage projection does
        // not repeat them as columns, so refusing to recover them would leave
        // every reloaded row unable to prove anything about its manifest. A
        // manifest that cannot be tied to this snapshot is UNKNOWN, never
        // complete.
        bool const carriesFields = !snapshot.graphDigest.empty() ||
            !snapshot.requirementIds.empty() || !snapshot.decisionIds.empty() ||
            !snapshot.taskContractDigests.empty();

        std::vector<ContextSourceIdentity> fieldSources;
        if (carriesFields)
        {
            if (HasEmptyOrDuplicateIdentity(snapshot.requirementIds) ||
                HasEmptyOrDuplicateIdentity(snapshot.decisionIds) ||
                HasEmptyOrDuplicateIdentity(snapshot.taskContractDigests))
            {
                out.label = "PARTIAL";
                out.reasonEn = "The snapshot carries an empty or duplicate source identity.";
                return out;
            }
            fieldSources = SourcesFromSnapshotFields(snapshot);
        }

        bool havePayload = false;
        std::vector<ContextSourceIdentity> payloadSources;
        if (!snapshot.canonicalPayload.empty())
        {
            auto const payloadDigest = ComputeJcsSha256(snapshot.canonicalPayload);
            if (!payloadDigest || snapshot.contextDigest.empty() ||
                *payloadDigest != snapshot.contextDigest)
            {
                out.reasonEn =
                    "The stored context payload does not match this snapshot's digest; coverage is unknown.";
                return out;
            }
            ContextPayloadReferences payload;
            if (!ParseCanonicalSnapshotPayload(snapshot.canonicalPayload, payload))
            {
                out.reasonEn =
                    "The stored context payload is not the controller's snapshot serialization; coverage is unknown.";
                return out;
            }
            if (payload.projectId != JsonQuote(snapshot.projectId) ||
                payload.approvedEpoch != JsonQuote(std::to_string(snapshot.approvedEpoch)) ||
                payload.graphRevision != JsonQuote(std::to_string(snapshot.graphRevision)))
            {
                out.reasonEn =
                    "The stored context payload does not preserve this snapshot's project, epoch or graph identity; coverage is unknown.";
                return out;
            }
            payloadSources = std::move(payload.sources);
            havePayload = true;
        }

        std::vector<ContextSourceIdentity> expected;
        if (carriesFields)
        {
            if (!havePayload)
            {
                // Without the payload the fields themselves must still be the
                // ones the digest commits to.
                auto const recomputed = ContextSynchronizer::ComputeSnapshotDigest(snapshot);
                if (!recomputed || snapshot.contextDigest.empty() ||
                    *recomputed != snapshot.contextDigest)
                {
                    out.reasonEn =
                        "The carried references cannot be verified against the snapshot digest; coverage is unknown.";
                    return out;
                }
            }
            else if (!SameSourceSet(fieldSources, payloadSources))
            {
                out.label = "PARTIAL";
                out.reasonEn = "The carried references disagree with the stored context payload.";
                return out;
            }
            expected = std::move(fieldSources);
        }
        else if (havePayload)
        {
            expected = std::move(payloadSources);
        }
        else
        {
            out.reasonEn =
                "The snapshot carries no reference identities and no verifiable payload; coverage is unknown.";
            return out;
        }

        if (!SameSourceSet(manifestSources, expected))
        {
            out.label = "PARTIAL";
            out.reasonEn = "The source manifest does not match the sources this snapshot references.";
            return out;
        }

        out.label = "COMPLETE";
        out.reasonEn =
            "The source manifest is well-formed, non-empty, matches the snapshot's sources and records no omitted dependency.";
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
                // Deliberate: coverage is stored state of an immutable record,
                // so a second registration that would change it is an explicit
                // conflict rather than a silent merge. Choosing either claim
                // would be an authorization nobody granted; the caller must
                // reconcile instead. (Coverage is a claim, not part of the
                // digest identity, but the record it labels is immutable.)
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
                else if (snapshot->snapshotId != query.snapshotId ||
                         snapshot->projectId != projectId ||
                         snapshot->approvedEpoch != approvedEpoch ||
                         snapshot->contextDigest != contextDigest)
                {
                    // Coverage of a different row says nothing about this barrier.
                    query.completeCoverage = false;
                    query.reasonEn =
                        "The reloaded context snapshot does not match the barrier identity.";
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
        // EvaluateBarrier already re-derives coverage and consults the store's
        // projection. Re-querying the store here would ask a projection that
        // reads the stored label a second time, after the validated answer had
        // been established, and could only re-introduce the trust the check
        // removed.
        return EvaluateBarrier(projectId, approvedEpoch, contextDigest).allApplied;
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
