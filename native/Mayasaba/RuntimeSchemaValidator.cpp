#include "RuntimeSchemaValidator.h"

#include "CanonicalJson.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace mayasaba::schema
{
    namespace
    {
        // Lightweight JSON DOM over already-canonicalized mayasaba-jcs-1 bytes.
        struct JsonNode
        {
            enum class Kind { Null, Bool, Number, String, Array, Object };
            Kind kind{ Kind::Null };
            bool boolVal{ false };
            std::string strVal; // Number raw text or decoded String
            std::vector<JsonNode> arrayItems;
            std::map<std::string, JsonNode, std::less<>> objectMembers;

            JsonNode const* find(std::string_view key) const noexcept
            {
                if (kind != Kind::Object) return nullptr;
                auto it = objectMembers.find(key);
                return it == objectMembers.end() ? nullptr : &it->second;
            }
        };

        class DomParser
        {
        public:
            explicit DomParser(std::string_view canonicalBytes) : s_(canonicalBytes) {}

            bool Parse(JsonNode& out)
            {
                SkipWs();
                if (!ParseValue(out)) return false;
                SkipWs();
                return pos_ == s_.size();
            }

        private:
            std::string_view s_;
            std::size_t pos_{ 0 };

            void SkipWs() noexcept
            {
                while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n'))
                    ++pos_;
            }

            bool ParseValue(JsonNode& out)
            {
                SkipWs();
                if (pos_ >= s_.size()) return false;
                char ch = s_[pos_];
                if (ch == '{') return ParseObject(out);
                if (ch == '[') return ParseArray(out);
                if (ch == '"')
                {
                    out.kind = JsonNode::Kind::String;
                    return ParseString(out.strVal);
                }
                if (ch == 't' && s_.substr(pos_, 4) == "true")
                {
                    pos_ += 4;
                    out.kind = JsonNode::Kind::Bool;
                    out.boolVal = true;
                    return true;
                }
                if (ch == 'f' && s_.substr(pos_, 5) == "false")
                {
                    pos_ += 5;
                    out.kind = JsonNode::Kind::Bool;
                    out.boolVal = false;
                    return true;
                }
                if (ch == 'n' && s_.substr(pos_, 4) == "null")
                {
                    pos_ += 4;
                    out.kind = JsonNode::Kind::Null;
                    return true;
                }
                if (ch == '-' || (ch >= '0' && ch <= '9'))
                {
                    std::size_t start = pos_;
                    while (pos_ < s_.size())
                    {
                        char c = s_[pos_];
                        if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.' || c == 'e' || c == 'E')
                            ++pos_;
                        else
                            break;
                    }
                    out.kind = JsonNode::Kind::Number;
                    out.strVal = std::string(s_.substr(start, pos_ - start));
                    return !out.strVal.empty();
                }
                return false;
            }

            bool ParseString(std::string& out)
            {
                if (pos_ >= s_.size() || s_[pos_] != '"') return false;
                ++pos_;
                out.clear();
                while (pos_ < s_.size())
                {
                    char c = s_[pos_++];
                    if (c == '"') return true;
                    if (c == '\\')
                    {
                        if (pos_ >= s_.size()) return false;
                        char esc = s_[pos_++];
                        switch (esc)
                        {
                        case '"':  out.push_back('"'); break;
                        case '\\': out.push_back('\\'); break;
                        case '/':  out.push_back('/'); break;
                        case 'b':  out.push_back('\b'); break;
                        case 'f':  out.push_back('\f'); break;
                        case 'n':  out.push_back('\n'); break;
                        case 'r':  out.push_back('\r'); break;
                        case 't':  out.push_back('\t'); break;
                        case 'u':
                        {
                            if (pos_ + 4 > s_.size()) return false;
                            unsigned cp = 0;
                            for (int i = 0; i < 4; ++i)
                            {
                                char h = s_[pos_++];
                                cp <<= 4;
                                if (h >= '0' && h <= '9') cp |= static_cast<unsigned>(h - '0');
                                else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned>(h - 'a' + 10);
                                else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned>(h - 'A' + 10);
                                else return false;
                            }
                            if (cp < 0x80)
                                out.push_back(static_cast<char>(cp));
                            else if (cp < 0x800)
                            {
                                out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                            }
                            else
                            {
                                out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                            }
                            break;
                        }
                        default:
                            return false;
                        }
                    }
                    else
                    {
                        out.push_back(c);
                    }
                }
                return false;
            }

            bool ParseArray(JsonNode& out)
            {
                if (pos_ >= s_.size() || s_[pos_] != '[') return false;
                ++pos_;
                out.kind = JsonNode::Kind::Array;
                SkipWs();
                if (pos_ < s_.size() && s_[pos_] == ']')
                {
                    ++pos_;
                    return true;
                }
                while (true)
                {
                    JsonNode item;
                    if (!ParseValue(item)) return false;
                    out.arrayItems.push_back(std::move(item));
                    SkipWs();
                    if (pos_ >= s_.size()) return false;
                    if (s_[pos_] == ']') { ++pos_; return true; }
                    if (s_[pos_] != ',') return false;
                    ++pos_;
                }
            }

            bool ParseObject(JsonNode& out)
            {
                if (pos_ >= s_.size() || s_[pos_] != '{') return false;
                ++pos_;
                out.kind = JsonNode::Kind::Object;
                SkipWs();
                if (pos_ < s_.size() && s_[pos_] == '}')
                {
                    ++pos_;
                    return true;
                }
                while (true)
                {
                    SkipWs();
                    std::string key;
                    if (!ParseString(key)) return false;
                    SkipWs();
                    if (pos_ >= s_.size() || s_[pos_] != ':') return false;
                    ++pos_;
                    JsonNode val;
                    if (!ParseValue(val)) return false;
                    out.objectMembers.emplace(std::move(key), std::move(val));
                    SkipWs();
                    if (pos_ >= s_.size()) return false;
                    if (s_[pos_] == '}') { ++pos_; return true; }
                    if (s_[pos_] != ',') return false;
                    ++pos_;
                }
            }
        };

        SchemaValidationResult Fail(std::string code, std::string path, std::string msg)
        {
            SchemaValidationResult r;
            r.valid = false;
            r.errorCode = std::move(code);
            r.fieldPath = std::move(path);
            r.diagnosticEn = std::move(msg);
            return r;
        }

        SchemaValidationResult Pass()
        {
            SchemaValidationResult r;
            r.valid = true;
            r.errorCode.clear();
            return r;
        }

        bool IsLowerSha256(std::string_view s) noexcept
        {
            if (s.size() != 64) return false;
            for (char c : s)
            {
                if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
                    return false;
            }
            return true;
        }

        bool IsIdempotencyKey(std::string_view s) noexcept
        {
            if (s.size() < 16 || s.size() > 256) return false;
            for (char c : s)
            {
                bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '.' || c == '_' || c == ':' || c == '-';
                if (!ok) return false;
            }
            return true;
        }

        bool IsInEnum(std::string_view val, std::initializer_list<char const*> allowed) noexcept
        {
            for (char const* item : allowed)
            {
                if (val == item) return true;
            }
            return false;
        }

        bool CheckClosedKeys(JsonNode const& obj,
                             std::string const& prefix,
                             std::initializer_list<char const*> required,
                             std::initializer_list<char const*> optional,
                             SchemaValidationResult& errOut)
        {
            if (obj.kind != JsonNode::Kind::Object)
            {
                errOut = Fail("SCHEMA_INVALID", prefix, "Expected JSON object at '" + prefix + "'.");
                return false;
            }
            for (char const* req : required)
            {
                if (obj.find(req) == nullptr)
                {
                    errOut = Fail("SCHEMA_INVALID", prefix + "." + req,
                        "Missing required field '" + prefix + "." + req + "'.");
                    return false;
                }
            }
            for (auto const& [k, v] : obj.objectMembers)
            {
                (void)v;
                bool known = false;
                for (char const* req : required) { if (k == req) { known = true; break; } }
                if (!known)
                {
                    for (char const* opt : optional) { if (k == opt) { known = true; break; } }
                }
                if (!known)
                {
                    errOut = Fail("SCHEMA_INVALID", prefix + "." + k,
                        "Unknown extra key '" + k + "' is forbidden by closed schema at '" + prefix + "'.");
                    return false;
                }
            }
            return true;
        }

        bool CheckContractVersion(JsonNode const& obj, std::string const& prefix, SchemaValidationResult& errOut)
        {
            auto const* node = obj.find("contract_version");
            if (!node || node->kind != JsonNode::Kind::String)
            {
                errOut = Fail("SCHEMA_INVALID", prefix + ".contract_version",
                    "Field 'contract_version' must be a string.");
                return false;
            }
            if (node->strVal != "1.0.0")
            {
                errOut = Fail("CONTRACT_VERSION_UNSUPPORTED", prefix + ".contract_version",
                    "Unsupported contract_version '" + node->strVal + "'; expected '1.0.0'.");
                return false;
            }
            return true;
        }

        bool CheckUuid(JsonNode const& obj, char const* key, std::string const& prefix, SchemaValidationResult& errOut)
        {
            auto const* node = obj.find(key);
            if (!node || node->kind != JsonNode::Kind::String || !canonical::IsCanonicalUuid(node->strVal))
            {
                errOut = Fail("SCHEMA_INVALID", prefix + "." + key,
                    "Field '" + prefix + "." + key + "' must be a canonical lowercase RFC 4122 UUID.");
                return false;
            }
            return true;
        }

        bool CheckSha256(JsonNode const& obj, char const* key, std::string const& prefix, SchemaValidationResult& errOut)
        {
            auto const* node = obj.find(key);
            if (!node || node->kind != JsonNode::Kind::String || !IsLowerSha256(node->strVal))
            {
                errOut = Fail("SCHEMA_INVALID", prefix + "." + key,
                    "Field '" + prefix + "." + key + "' must be a 64-character lowercase hex SHA-256 digest.");
                return false;
            }
            return true;
        }

        bool CheckTimestamp(JsonNode const& obj, char const* key, std::string const& prefix, SchemaValidationResult& errOut)
        {
            auto const* node = obj.find(key);
            if (!node || node->kind != JsonNode::Kind::String || !canonical::IsCanonicalUtcTimestamp(node->strVal))
            {
                errOut = Fail("SCHEMA_INVALID", prefix + "." + key,
                    "Field '" + prefix + "." + key + "' must be a valid UTC timestamp (YYYY-MM-DDTHH:MM:SS.mmmZ).");
                return false;
            }
            return true;
        }

        bool CheckCanonicalUint(JsonNode const& obj,
                                char const* key,
                                std::string const& prefix,
                                std::uint64_t minVal,
                                std::uint64_t maxVal,
                                SchemaValidationResult& errOut)
        {
            auto const* node = obj.find(key);
            if (!node || node->kind != JsonNode::Kind::String || !canonical::IsCanonicalUnsignedInteger(node->strVal))
            {
                errOut = Fail("SCHEMA_INVALID", prefix + "." + key,
                    "Field '" + prefix + "." + key + "' must be a canonical unsigned integer string.");
                return false;
            }
            std::uint64_t parsed = 0;
            auto [ptr, ec] = std::from_chars(node->strVal.data(), node->strVal.data() + node->strVal.size(), parsed);
            if (ec != std::errc{} || ptr != node->strVal.data() + node->strVal.size() || parsed < minVal || parsed > maxVal)
            {
                errOut = Fail("SCHEMA_INVALID", prefix + "." + key,
                    "Integer '" + prefix + "." + key + "' is out of range [" +
                    std::to_string(minVal) + ", " + std::to_string(maxVal) + "].");
                return false;
            }
            return true;
        }

        bool CheckNonEmptyString(JsonNode const& obj,
                                 char const* key,
                                 std::string const& prefix,
                                 std::size_t minLen,
                                 std::size_t maxLen,
                                 SchemaValidationResult& errOut)
        {
            auto const* node = obj.find(key);
            if (!node || node->kind != JsonNode::Kind::String ||
                node->strVal.size() < minLen || node->strVal.size() > maxLen)
            {
                errOut = Fail("SCHEMA_INVALID", prefix + "." + key,
                    "Field '" + prefix + "." + key + "' must be a string of length [" +
                    std::to_string(minLen) + ", " + std::to_string(maxLen) + "].");
                return false;
            }
            return true;
        }

        bool CheckBool(JsonNode const& obj, char const* key, std::string const& prefix, SchemaValidationResult& errOut)
        {
            auto const* node = obj.find(key);
            if (!node || node->kind != JsonNode::Kind::Bool)
            {
                errOut = Fail("SCHEMA_INVALID", prefix + "." + key,
                    "Field '" + prefix + "." + key + "' must be a boolean.");
                return false;
            }
            return true;
        }

        bool CheckEnum(JsonNode const& obj,
                       char const* key,
                       std::string const& prefix,
                       std::initializer_list<char const*> allowed,
                       SchemaValidationResult& errOut)
        {
            auto const* node = obj.find(key);
            if (!node || node->kind != JsonNode::Kind::String || !IsInEnum(node->strVal, allowed))
            {
                errOut = Fail("SCHEMA_INVALID", prefix + "." + key,
                    "Field '" + prefix + "." + key + "' has an invalid enum value" +
                    (node && node->kind == JsonNode::Kind::String ? (" '" + node->strVal + "'") : "") + ".");
                return false;
            }
            return true;
        }

        bool CheckUuidArray(JsonNode const& obj,
                            char const* key,
                            std::string const& prefix,
                            std::size_t maxItems,
                            SchemaValidationResult& errOut)
        {
            auto const* arr = obj.find(key);
            if (!arr || arr->kind != JsonNode::Kind::Array)
            {
                errOut = Fail("SCHEMA_INVALID", prefix + "." + key,
                    "Field '" + prefix + "." + key + "' must be an array of UUIDs.");
                return false;
            }
            if (arr->arrayItems.size() > maxItems)
            {
                errOut = Fail("SCHEMA_INVALID", prefix + "." + key,
                    "Array '" + prefix + "." + key + "' exceeds maxItems (" + std::to_string(maxItems) + ").");
                return false;
            }
            std::set<std::string> seen;
            for (std::size_t i = 0; i < arr->arrayItems.size(); ++i)
            {
                auto const& item = arr->arrayItems[i];
                if (item.kind != JsonNode::Kind::String || !canonical::IsCanonicalUuid(item.strVal))
                {
                    errOut = Fail("SCHEMA_INVALID", prefix + "." + key + "[" + std::to_string(i) + "]",
                        "Array element must be a canonical UUID.");
                    return false;
                }
                if (!seen.insert(item.strVal).second)
                {
                    errOut = Fail("SCHEMA_INVALID", prefix + "." + key + "[" + std::to_string(i) + "]",
                        "Duplicate UUID in uniqueItems array '" + prefix + "." + key + "'.");
                    return false;
                }
            }
            return true;
        }

        bool CheckStringArray(JsonNode const& obj,
                              char const* key,
                              std::string const& prefix,
                              std::size_t minItems,
                              std::size_t maxItems,
                              SchemaValidationResult& errOut)
        {
            auto const* arr = obj.find(key);
            if (!arr || arr->kind != JsonNode::Kind::Array)
            {
                errOut = Fail("SCHEMA_INVALID", prefix + "." + key,
                    "Field '" + prefix + "." + key + "' must be an array of strings.");
                return false;
            }
            if (arr->arrayItems.size() < minItems || arr->arrayItems.size() > maxItems)
            {
                errOut = Fail("SCHEMA_INVALID", prefix + "." + key,
                    "Array '" + prefix + "." + key + "' item count is out of bounds.");
                return false;
            }
            for (std::size_t i = 0; i < arr->arrayItems.size(); ++i)
            {
                auto const& item = arr->arrayItems[i];
                if (item.kind != JsonNode::Kind::String || item.strVal.empty() || item.strVal.size() > 4096)
                {
                    errOut = Fail("SCHEMA_INVALID", prefix + "." + key + "[" + std::to_string(i) + "]",
                        "Array element must be a non-empty string.");
                    return false;
                }
            }
            return true;
        }

        SchemaValidationResult ValidateCommandEnvelopeNode(JsonNode const& root)
        {
            SchemaValidationResult err;
            if (!CheckClosedKeys(root, "CommandEnvelope",
                    { "contract_version", "command_id", "command_type", "owner", "operation",
                      "expected_record_version", "authority", "payload", "payload_digest" },
                    {}, err))
                return err;
            if (!CheckContractVersion(root, "CommandEnvelope", err)) return err;
            if (!CheckUuid(root, "command_id", "CommandEnvelope", err)) return err;
            if (!CheckEnum(root, "owner", "CommandEnvelope", {
                    "PROJECT_SERVICE", "REQUIREMENT_SERVICE", "MESSAGE_CONTRIBUTION_SERVICE",
                    "WORK_REQUEST_AUTHORITY_SERVICE", "DECISION_SERVICE", "ORCHESTRATOR",
                    "COUNCIL_ENGINE", "MCF_V2", "AGENT_GATEWAY", "CONTEXT_SYNCHRONIZER",
                    "TASK_DAG_ENGINE", "WORKSPACE_MANAGER", "LOCAL_EXECUTION_KERNEL",
                    "VALIDATION_REPAIR_ENGINE", "EVIDENCE_ENGINE", "POLICY_ENGINE", "SQLITE_STORAGE"
                }, err))
                return err;
            if (!CheckEnum(root, "command_type", "CommandEnvelope", {
                    "BindProjectRoot", "AdvanceProjectPhase", "ReturnProjectPhase", "CommitProjectEpoch",
                    "PauseProject", "ResumeProject", "StopProject", "StartProjectSessions",
                    "BeginProjectRecovery", "RecordProjectBlock", "BeginCloseProject",
                    "CommitProjectClosure", "AbortProjectClosure", "ReopenProject",
                    "SubmitUserContribution", "DiscardDraft", "ApproveBoundAction", "RevokeBoundAction",
                    "StartAgentSession", "RecordSessionStarted", "AssignSessionOperation", "RecordSessionIdle",
                    "PauseAgentSession", "ConfirmSessionPaused", "ResumeAgentSession", "StopAgentSession",
                    "ConfirmSessionStopped", "RecordSessionFailure", "RecordSessionUnknown", "RetireAgentSession",
                    "EnqueueEnvelope", "BeginDelivery", "PersistInboxReceipt", "AcknowledgeReceipt",
                    "RecordDeliveryTimeout", "ExhaustDelivery", "ExpireDisposable", "ReplayEnvelope",
                    "RequestContextSnapshot", "BeginContextBuild", "SealContextSnapshot",
                    "RecordPartialContext", "RecordContextFailure", "BeginContextApplication",
                    "ConfirmContextApplied", "InvalidateContext", "RebuildContext", "BlockContext",
                    "CreateTask", "AuthorizeTask", "EvaluateTaskDependencies", "StartTaskAttempt",
                    "BeginTaskVerification", "CompleteTask", "RecordTaskFailure", "BlockTask",
                    "CancelTask", "InvalidateTask",
                    "RequestLease", "GrantLease", "RenewLease", "BeginLeaseExpiry", "ConfirmLeaseExpired",
                    "RevokeLease", "ConfirmLeaseRevoked", "ReleaseLease", "RecordLeaseUnknown", "BlockLease",
                    "CreateCouncilPoint", "BeginProposalCollection", "FreezeProposals", "BeginCritiques",
                    "CloseCritiques", "CloseRebuttals", "SubmitSynthesis", "SealCouncilRound",
                    "PauseCouncilRound", "ResumeCouncilRound", "BlockCouncilRound",
                    "CreateSynchronizationBarrier", "OpenSynchronizationBarrier", "RecordBarrierApplication",
                    "SatisfySynchronizationBarrier", "ReleaseSynchronizationBarrier",
                    "InvalidateSynchronizationBarrier", "BlockSynchronizationBarrier",
                    "BeginSessionHandoff", "ConfirmSourceFenced", "AttachSuccessor",
                    "ConfirmSuccessorApplied", "CompleteSessionHandoff", "BlockSessionHandoff", "ResumeSessionHandoff",
                    "RequestExecution", "AdmitExecution", "BeginExecution", "RecordExecutionStartFailure",
                    "ConfirmExecutionRunning", "RequestExecutionCancellation", "ConfirmExecutionCancelled",
                    "RecordExecutionExit", "RecordExecutionUnknown", "ReconcileExecution",
                    "CreateValidationCheck", "RunValidationCheck", "RecordValidationResult",
                    "InvalidateValidation", "RerunValidation",
                    "CreateFailureDiagnostic", "PlanRepair", "AuthorizeRepair", "StartRepairAttempt",
                    "BeginRepairRevalidation", "CompleteRepair", "RecordRepairFailure", "BlockRepair", "CancelRepair",
                    "PreparePublication", "RecordPublicationObservation", "ReconcilePublication",
                    "CreateBackup", "RunCleanupPlan", "InstallApprovedUpdate"
                }, err))
                return err;
            if (!CheckCanonicalUint(root, "expected_record_version", "CommandEnvelope", 0, UINT64_MAX, err))
                return err;
            if (!CheckSha256(root, "payload_digest", "CommandEnvelope", err)) return err;

            auto const* payload = root.find("payload");
            if (!payload || payload->kind != JsonNode::Kind::Object || payload->objectMembers.size() > 256)
                return Fail("SCHEMA_INVALID", "CommandEnvelope.payload", "Field 'payload' must be a JSON object with at most 256 properties.");

            // OperationIdentity
            auto const* op = root.find("operation");
            if (!CheckClosedKeys(*op, "CommandEnvelope.operation",
                    { "operation_id", "idempotency_key", "project_id", "approved_epoch", "issued_at_utc", "active_deadline_ms" },
                    { "wall_reauthorization_at_utc" }, err))
                return err;
            if (!CheckUuid(*op, "operation_id", "CommandEnvelope.operation", err)) return err;
            auto const* ik = op->find("idempotency_key");
            if (!ik || ik->kind != JsonNode::Kind::String || !IsIdempotencyKey(ik->strVal))
                return Fail("SCHEMA_INVALID", "CommandEnvelope.operation.idempotency_key",
                    "Invalid idempotency_key (must be 16..256 chars of [A-Za-z0-9._:-]).");
            if (!CheckUuid(*op, "project_id", "CommandEnvelope.operation", err)) return err;
            if (!CheckCanonicalUint(*op, "approved_epoch", "CommandEnvelope.operation", 0, UINT64_MAX, err)) return err;
            if (!CheckTimestamp(*op, "issued_at_utc", "CommandEnvelope.operation", err)) return err;
            if (!CheckCanonicalUint(*op, "active_deadline_ms", "CommandEnvelope.operation", 1, UINT64_MAX, err)) return err;
            if (op->find("wall_reauthorization_at_utc") != nullptr &&
                !CheckTimestamp(*op, "wall_reauthorization_at_utc", "CommandEnvelope.operation", err))
                return err;

            // AuthorityReference array
            auto const* auth = root.find("authority");
            if (!auth || auth->kind != JsonNode::Kind::Array || auth->arrayItems.empty() || auth->arrayItems.size() > 64)
                return Fail("SCHEMA_INVALID", "CommandEnvelope.authority",
                    "Field 'authority' must be a non-empty array of 1..64 AuthorityReference objects.");
            for (std::size_t i = 0; i < auth->arrayItems.size(); ++i)
            {
                std::string p = "CommandEnvelope.authority[" + std::to_string(i) + "]";
                auto const& item = auth->arrayItems[i];
                if (!CheckClosedKeys(item, p,
                        { "authority_type", "authority_id", "authority_revision", "scope_digest" },
                        { "expires_at_utc", "revoked_at_utc" }, err))
                    return err;
                if (!CheckEnum(item, "authority_type", p, {
                        "USER_ACTION", "REQUIREMENT_APPROVAL", "BINDING_DECISION",
                        "WORK_REQUEST_AUTHORIZATION", "POLICY_PERMISSION", "TASK_CONTRACT", "LEASE"
                    }, err))
                    return err;
                if (!CheckUuid(item, "authority_id", p, err)) return err;
                if (!CheckCanonicalUint(item, "authority_revision", p, 0, UINT64_MAX, err)) return err;
                if (!CheckSha256(item, "scope_digest", p, err)) return err;
                if (item.find("expires_at_utc") != nullptr && !CheckTimestamp(item, "expires_at_utc", p, err)) return err;
                if (item.find("revoked_at_utc") != nullptr && !CheckTimestamp(item, "revoked_at_utc", p, err)) return err;
            }
            return Pass();
        }

        SchemaValidationResult ValidateWorkRequestNode(JsonNode const& root)
        {
            SchemaValidationResult err;
            if (!CheckClosedKeys(root, "WorkRequest",
                    { "contract_version", "work_request_id", "project_id", "contribution_id", "operation_id",
                      "idempotency_key", "approved_epoch", "context_digest", "normalized_scope",
                      "requirement_ids", "decision_ids", "status", "created_at_utc" },
                    { "authorization_command_id", "policy_rule_id", "block_reason_en" }, err))
                return err;
            if (!CheckContractVersion(root, "WorkRequest", err)) return err;
            if (!CheckUuid(root, "work_request_id", "WorkRequest", err)) return err;
            if (!CheckUuid(root, "project_id", "WorkRequest", err)) return err;
            if (!CheckUuid(root, "contribution_id", "WorkRequest", err)) return err;
            if (!CheckUuid(root, "operation_id", "WorkRequest", err)) return err;
            auto const* ik = root.find("idempotency_key");
            if (!ik || ik->kind != JsonNode::Kind::String || !IsIdempotencyKey(ik->strVal))
                return Fail("SCHEMA_INVALID", "WorkRequest.idempotency_key",
                    "Invalid idempotency_key (must be 16..256 chars of [A-Za-z0-9._:-]).");
            if (!CheckCanonicalUint(root, "approved_epoch", "WorkRequest", 0, UINT64_MAX, err)) return err;
            if (!CheckSha256(root, "context_digest", "WorkRequest", err)) return err;
            if (!CheckNonEmptyString(root, "normalized_scope", "WorkRequest", 1, 8192, err)) return err;
            if (!CheckUuidArray(root, "requirement_ids", "WorkRequest", 256, err)) return err;
            if (!CheckUuidArray(root, "decision_ids", "WorkRequest", 256, err)) return err;
            if (!CheckEnum(root, "status", "WorkRequest",
                    { "REQUESTED", "AUTHORIZED", "BLOCKED", "COMPLETED", "CANCELLED", "SUPERSEDED" }, err))
                return err;
            if (!CheckTimestamp(root, "created_at_utc", "WorkRequest", err)) return err;
            if (root.find("authorization_command_id") != nullptr &&
                !CheckUuid(root, "authorization_command_id", "WorkRequest", err))
                return err;
            if (root.find("policy_rule_id") != nullptr &&
                !CheckNonEmptyString(root, "policy_rule_id", "WorkRequest", 1, 128, err))
                return err;
            if (root.find("block_reason_en") != nullptr &&
                !CheckNonEmptyString(root, "block_reason_en", "WorkRequest", 1, 2048, err))
                return err;
            return Pass();
        }

        SchemaValidationResult ValidateTaskContractNode(JsonNode const& root)
        {
            SchemaValidationResult err;
            if (!CheckClosedKeys(root, "TaskContract",
                    { "contract_version", "task_id", "project_id", "work_request_id", "approved_epoch",
                      "graph_revision", "snapshot_digest", "assigned_cli", "objective_en",
                      "allowed_read_paths", "allowed_write_paths", "forbidden_paths",
                      "criterion_ids", "contract_digest" },
                    { "dependency_task_ids", "approved_commands", "max_active_ms", "created_at_utc" }, err))
                return err;
            if (!CheckContractVersion(root, "TaskContract", err)) return err;
            if (!CheckUuid(root, "task_id", "TaskContract", err)) return err;
            if (!CheckUuid(root, "project_id", "TaskContract", err)) return err;
            if (!CheckUuid(root, "work_request_id", "TaskContract", err)) return err;
            if (!CheckCanonicalUint(root, "approved_epoch", "TaskContract", 0, UINT64_MAX, err)) return err;
            if (!CheckCanonicalUint(root, "graph_revision", "TaskContract", 1, UINT64_MAX, err)) return err;
            if (!CheckSha256(root, "snapshot_digest", "TaskContract", err)) return err;
            if (!CheckEnum(root, "assigned_cli", "TaskContract", { "HERMES_AGENT", "KILO_CODE", "CLAUDE_CODE" }, err))
                return err;
            if (!CheckNonEmptyString(root, "objective_en", "TaskContract", 1, 4096, err)) return err;
            if (!CheckStringArray(root, "allowed_read_paths", "TaskContract", 0, 512, err)) return err;
            if (!CheckStringArray(root, "allowed_write_paths", "TaskContract", 0, 512, err)) return err;
            if (!CheckStringArray(root, "forbidden_paths", "TaskContract", 0, 512, err)) return err;
            if (!CheckStringArray(root, "criterion_ids", "TaskContract", 1, 256, err)) return err;
            if (!CheckSha256(root, "contract_digest", "TaskContract", err)) return err;
            if (root.find("dependency_task_ids") != nullptr &&
                !CheckUuidArray(root, "dependency_task_ids", "TaskContract", 256, err))
                return err;
            if (root.find("approved_commands") != nullptr &&
                !CheckStringArray(root, "approved_commands", "TaskContract", 0, 128, err))
                return err;
            if (root.find("max_active_ms") != nullptr &&
                !CheckCanonicalUint(root, "max_active_ms", "TaskContract", 1, 86400000ull, err))
                return err;
            if (root.find("created_at_utc") != nullptr &&
                !CheckTimestamp(root, "created_at_utc", "TaskContract", err))
                return err;
            return Pass();
        }

        SchemaValidationResult ValidateValidationVerdictNode(JsonNode const& root)
        {
            SchemaValidationResult err;
            if (!CheckClosedKeys(root, "ValidationVerdict",
                    { "contract_version", "matrix_id", "project_id", "task_id", "attempt_id",
                      "work_kind", "criterion_id", "oracle_class", "verdict", "blocking",
                      "manifest_digest", "failure_class", "observed_at_utc" },
                    { "failure_signature", "diagnostic_en", "evidence_refs" }, err))
                return err;
            if (!CheckContractVersion(root, "ValidationVerdict", err)) return err;
            if (!CheckUuid(root, "matrix_id", "ValidationVerdict", err)) return err;
            if (!CheckUuid(root, "project_id", "ValidationVerdict", err)) return err;
            if (!CheckUuid(root, "task_id", "ValidationVerdict", err)) return err;
            if (!CheckUuid(root, "attempt_id", "ValidationVerdict", err)) return err;
            if (!CheckEnum(root, "work_kind", "ValidationVerdict",
                    { "SOFTWARE_CODE", "DOCUMENT_REPORT", "DATA_TRANSFORM" }, err))
                return err;
            if (!CheckNonEmptyString(root, "criterion_id", "ValidationVerdict", 1, 128, err)) return err;
            if (!CheckEnum(root, "oracle_class", "ValidationVerdict", {
                    "ARTIFACT_INTEGRITY", "DOCUMENT_STRUCTURE", "DATA_SCHEMA_INTEGRITY",
                    "ENGLISH_PROSE_ONLY", "CITATION_VERIFICATION", "BUILD_COMPILE",
                    "UNIT_INTEGRATION_TEST", "RUNTIME_E2E", "CUSTOM_DETERMINISTIC"
                }, err))
                return err;
            if (!CheckEnum(root, "verdict", "ValidationVerdict",
                    { "PASS", "FAIL", "INCONCLUSIVE", "BLOCKED", "NOT_APPLICABLE" }, err))
                return err;
            if (!CheckBool(root, "blocking", "ValidationVerdict", err)) return err;
            if (!CheckSha256(root, "manifest_digest", "ValidationVerdict", err)) return err;
            if (!CheckEnum(root, "failure_class", "ValidationVerdict", {
                    "NONE", "CODE_OR_TEST", "INTEGRATION_CONFLICT", "STALE_CONTEXT",
                    "DEPENDENCY_OR_TOOLCHAIN", "CLI_OR_PROVIDER", "POLICY_OR_SCOPE",
                    "EXTERNAL_ENVIRONMENT", "ENGLISH_POLICY_VIOLATION", "UNKNOWN"
                }, err))
                return err;
            if (!CheckTimestamp(root, "observed_at_utc", "ValidationVerdict", err)) return err;
            if (root.find("failure_signature") != nullptr &&
                !CheckSha256(root, "failure_signature", "ValidationVerdict", err))
                return err;
            if (root.find("diagnostic_en") != nullptr &&
                !CheckNonEmptyString(root, "diagnostic_en", "ValidationVerdict", 1, 2048, err))
                return err;
            if (root.find("evidence_refs") != nullptr &&
                !CheckStringArray(root, "evidence_refs", "ValidationVerdict", 0, 256, err))
                return err;
            return Pass();
        }

        SchemaValidationResult ValidateDeliverySummaryNode(JsonNode const& root)
        {
            SchemaValidationResult err;
            if (!CheckClosedKeys(root, "DeliverySummary",
                    { "contract_version", "summary_id", "publication_id", "project_id", "task_id",
                      "attempt_id", "disposition", "card_title_en", "summary_en",
                      "artifacts", "validation_verdicts", "published_at_utc" },
                    { "conflicts" }, err))
                return err;
            if (!CheckContractVersion(root, "DeliverySummary", err)) return err;
            if (!CheckUuid(root, "summary_id", "DeliverySummary", err)) return err;
            if (!CheckUuid(root, "publication_id", "DeliverySummary", err)) return err;
            if (!CheckUuid(root, "project_id", "DeliverySummary", err)) return err;
            if (!CheckUuid(root, "task_id", "DeliverySummary", err)) return err;
            if (!CheckUuid(root, "attempt_id", "DeliverySummary", err)) return err;
            if (!CheckEnum(root, "disposition", "DeliverySummary",
                    { "PUBLISHED", "CONFLICT_DETECTED", "FAILED", "RECOVERED" }, err))
                return err;
            if (!CheckNonEmptyString(root, "card_title_en", "DeliverySummary", 1, 256, err)) return err;
            if (!CheckNonEmptyString(root, "summary_en", "DeliverySummary", 1, 4096, err)) return err;
            if (!CheckTimestamp(root, "published_at_utc", "DeliverySummary", err)) return err;

            auto const* arts = root.find("artifacts");
            if (!arts || arts->kind != JsonNode::Kind::Array || arts->arrayItems.size() > 256)
                return Fail("SCHEMA_INVALID", "DeliverySummary.artifacts",
                    "Field 'artifacts' must be an array of at most 256 artifact items.");
            for (std::size_t i = 0; i < arts->arrayItems.size(); ++i)
            {
                std::string p = "DeliverySummary.artifacts[" + std::to_string(i) + "]";
                auto const& item = arts->arrayItems[i];
                if (!CheckClosedKeys(item, p,
                        { "relative_path", "sha256", "byte_size", "verified_post_publication" }, {}, err))
                    return err;
                if (!CheckNonEmptyString(item, "relative_path", p, 1, 1024, err)) return err;
                if (!CheckSha256(item, "sha256", p, err)) return err;
                if (!CheckCanonicalUint(item, "byte_size", p, 0, UINT64_MAX, err)) return err;
                if (!CheckBool(item, "verified_post_publication", p, err)) return err;
            }

            auto const* verdicts = root.find("validation_verdicts");
            if (!verdicts || verdicts->kind != JsonNode::Kind::Array || verdicts->arrayItems.size() > 256)
                return Fail("SCHEMA_INVALID", "DeliverySummary.validation_verdicts",
                    "Field 'validation_verdicts' must be an array of at most 256 verdict items.");
            for (std::size_t i = 0; i < verdicts->arrayItems.size(); ++i)
            {
                std::string p = "DeliverySummary.validation_verdicts[" + std::to_string(i) + "]";
                auto const& item = verdicts->arrayItems[i];
                if (!CheckClosedKeys(item, p,
                        { "criterion_id", "oracle_class", "verdict", "blocking", "diagnostic_en" }, {}, err))
                    return err;
                if (!CheckNonEmptyString(item, "criterion_id", p, 1, 128, err)) return err;
                if (!CheckNonEmptyString(item, "oracle_class", p, 1, 128, err)) return err;
                if (!CheckEnum(item, "verdict", p,
                        { "PASS", "FAIL", "INCONCLUSIVE", "BLOCKED", "NOT_APPLICABLE" }, err))
                    return err;
                if (!CheckBool(item, "blocking", p, err)) return err;
                if (!CheckNonEmptyString(item, "diagnostic_en", p, 1, 2048, err)) return err;
            }

            if (auto const* conflicts = root.find("conflicts"))
            {
                if (conflicts->kind != JsonNode::Kind::Array || conflicts->arrayItems.size() > 256)
                    return Fail("SCHEMA_INVALID", "DeliverySummary.conflicts",
                        "Field 'conflicts' must be an array of at most 256 conflict items.");
                for (std::size_t i = 0; i < conflicts->arrayItems.size(); ++i)
                {
                    std::string p = "DeliverySummary.conflicts[" + std::to_string(i) + "]";
                    auto const& item = conflicts->arrayItems[i];
                    if (!CheckClosedKeys(item, p, { "relative_path", "reason_en" }, {}, err)) return err;
                    if (!CheckNonEmptyString(item, "relative_path", p, 1, 1024, err)) return err;
                    if (!CheckNonEmptyString(item, "reason_en", p, 1, 2048, err)) return err;
                }
            }
            return Pass();
        }
    }

    char const* ContractTargetText(ContractTarget target) noexcept
    {
        switch (target)
        {
        case ContractTarget::CommandEnvelope:   return "CommandEnvelope";
        case ContractTarget::WorkRequest:       return "WorkRequest";
        case ContractTarget::TaskContract:      return "TaskContract";
        case ContractTarget::ValidationVerdict: return "ValidationVerdict";
        case ContractTarget::DeliverySummary:   return "DeliverySummary";
        }
        return "Unknown";
    }

    SchemaValidationResult RuntimeSchemaValidator::Validate(
        ContractTarget target,
        std::string_view utf8Json)
    {
        auto canon = canonical::Canonicalize(utf8Json);
        if (!canon.ok())
        {
            return Fail(canonical::ErrorCodeText(canon.error), "$",
                std::string("Input failed mayasaba-jcs-1 canonical parsing: ") +
                canonical::ErrorCodeText(canon.error) + ".");
        }

        JsonNode root;
        DomParser parser(canon.bytes);
        if (!parser.Parse(root) || root.kind != JsonNode::Kind::Object)
        {
            return Fail("SCHEMA_INVALID", "$", "Top-level contract document must be a JSON object.");
        }

        switch (target)
        {
        case ContractTarget::CommandEnvelope:   return ValidateCommandEnvelopeNode(root);
        case ContractTarget::WorkRequest:       return ValidateWorkRequestNode(root);
        case ContractTarget::TaskContract:      return ValidateTaskContractNode(root);
        case ContractTarget::ValidationVerdict: return ValidateValidationVerdictNode(root);
        case ContractTarget::DeliverySummary:   return ValidateDeliverySummaryNode(root);
        }
        return Fail("SCHEMA_INVALID", "$", "Unknown contract target.");
    }

    SchemaValidationResult RuntimeSchemaValidator::ValidateCommandEnvelope(std::string_view utf8Json)
    {
        return Validate(ContractTarget::CommandEnvelope, utf8Json);
    }

    SchemaValidationResult RuntimeSchemaValidator::ValidateWorkRequest(std::string_view utf8Json)
    {
        return Validate(ContractTarget::WorkRequest, utf8Json);
    }

    SchemaValidationResult RuntimeSchemaValidator::ValidateTaskContract(std::string_view utf8Json)
    {
        return Validate(ContractTarget::TaskContract, utf8Json);
    }

    SchemaValidationResult RuntimeSchemaValidator::ValidateValidationVerdict(std::string_view utf8Json)
    {
        return Validate(ContractTarget::ValidationVerdict, utf8Json);
    }

    SchemaValidationResult RuntimeSchemaValidator::ValidateDeliverySummary(std::string_view utf8Json)
    {
        return Validate(ContractTarget::DeliverySummary, utf8Json);
    }
}
