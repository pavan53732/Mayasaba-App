#pragma once
// Runtime Schema Validator (CB-14, WinUI-independent, pch-free).
//
// Enforces closed-shape v1 JSON contract conformance for enabled commands and
// records at runtime before authoritative state transitions or persistence.
//
// Invariants (docs/contracts/schemas/v1/README.md, AGENTS.md §4.4):
//   - Parses via mayasaba-jcs-1 (CanonicalJson) first, enforcing C09 parser
//     limits (1 MiB, depth 64, 10k members, 64 KiB string), strict UTF-8,
//     no BOM, no duplicate keys, and no NaN/Infinity/-0.
//   - Rejects missing required fields, unknown extra keys (closed schema),
//     invalid enum values, invalid hex SHA-256 lengths, invalid UUIDs,
//     invalid UTC timestamps (including calendar dates), and out-of-range
//     integers fail-closed with precise English diagnostics.

#include <string>
#include <string_view>

namespace mayasaba::schema
{
    enum class ContractTarget
    {
        CommandEnvelope = 0,
        WorkRequest,
        TaskContract,
        ValidationVerdict,
        DeliverySummary,
    };

    char const* ContractTargetText(ContractTarget target) noexcept;

    struct SchemaValidationResult
    {
        bool valid{ false };
        std::string errorCode{ "SCHEMA_INVALID" }; // Empty when valid
        std::string fieldPath;
        std::string diagnosticEn;

        bool ok() const noexcept { return valid; }
    };

    class RuntimeSchemaValidator
    {
    public:
        static SchemaValidationResult Validate(
            ContractTarget target,
            std::string_view utf8Json);

        static SchemaValidationResult ValidateCommandEnvelope(std::string_view utf8Json);
        static SchemaValidationResult ValidateWorkRequest(std::string_view utf8Json);
        static SchemaValidationResult ValidateTaskContract(std::string_view utf8Json);
        static SchemaValidationResult ValidateValidationVerdict(std::string_view utf8Json);
        static SchemaValidationResult ValidateDeliverySummary(std::string_view utf8Json);
    };
}
