#pragma once
// Policy Engine (Layer 12): deterministic fail-closed authorization evaluator
// for material actions across workspaces, tasks, leases, execution, network,
// and controller-mediated publication.
//
// Preserves strict authority separation:
// - PolicyEngine evaluates current authority, epoch, lease/fencingVersion,
//   OperationProfile, path containment, and prohibited tools/flags.
// - It does not mutate Task/DAG leases, launch processes, or touch SQLite.
// - Unknown, stale, or unverifiable state always fails closed.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mayasaba::policy
{
    enum class CliId
    {
        Unknown = 0,
        HermesAgent,
        KiloCode,
        ClaudeCode
    };

    char const* CliIdName(CliId cli) noexcept;

    enum class ErrorCode
    {
        None = 0,
        SchemaInvalid,
        AuthorityMissing,
        AuthorityStale,
        AuthorityRevoked,
        PolicyDenied,
        ProjectMismatch,
        EpochMismatch,
        StaleVersion,
        IllegalState,
        PreconditionFailed,
        DeadlineExpired,
        ConfinementUnproven,
        PathIdentityUnsafe,
        CapabilityUnavailable,
        ConflictingUserEdit,
        InstanceOwnershipConflict,
        InternalError
    };

    char const* ErrorCodeName(ErrorCode code) noexcept;

    enum class RetryKind
    {
        Never = 0,
        AfterUserAction,
        AfterReconciliation,
        SafeIdenticalReplay
    };

    enum class MaterialAction
    {
        Unknown = 0,
        ReadWorkspace,
        WriteWorkspace,
        ExecuteCommand,
        NetworkAccess,
        PublishToRoot
    };

    enum class ActorKind
    {
        Unknown = 0,
        Agent,
        Controller
    };

    enum class ProjectClosureStatus
    {
        Unknown = 0,
        Open,
        Closing,
        Closed,
        Reopening
    };

    enum class LeasePolicyStatus
    {
        Unknown = 0,
        Requested,
        Active,
        Expiring,
        Expired,
        Revoking,
        Revoked,
        Released,
        Blocked
    };

    enum class ConfinementMode
    {
        Unproven = 0,
        ControllerMediatedStaging,
        RestrictedToken,
        RestrictedLowIntegrity,
        AppContainer,
        JobObjectPlusStagingWithPathMediation
    };

    enum class NetworkPolicy
    {
        Denied = 0,
        ApprovedWebToolsOnly,
        ExplicitAllowlist
    };

    struct OperationProfile
    {
        std::string profileId;
        ConfinementMode confinementMode{ ConfinementMode::Unproven };
        bool confinementProven{ false };
        bool requireOsNetworkIsolation{ false };
        std::vector<MaterialAction> allowedActions;
        NetworkPolicy networkPolicy{ NetworkPolicy::Denied };
        std::vector<std::string> allowedCapabilities;
        std::vector<std::string> prohibitedTools;
        std::vector<std::string> prohibitedFlags;
        std::vector<std::wstring> allowedReadRoots;
        std::vector<std::wstring> allowedWriteRoots;
        std::vector<std::wstring> forbiddenPaths;
        std::vector<std::wstring> explicitRuntimeConfigExceptions;
        std::vector<std::string> allowedNetworkHosts;
        std::vector<std::string> prohibitedNetworkHosts;
        bool forbidModelOverrideFlags{ true };
        bool forbidBypassFlags{ true };
        std::uint64_t maxActiveMs{ 3600000ULL };
    };

    struct LeasePolicySnapshot
    {
        std::string leaseId;
        std::string taskId;
        std::string attemptId;
        std::string projectId;
        std::uint64_t approvedEpoch{ 0 };
        CliId assignedCli{ CliId::Unknown };
        LeasePolicyStatus status{ LeasePolicyStatus::Unknown };
        std::uint64_t fencingVersion{ 0 };
        std::uint64_t minimumAcceptedFencingVersion{ 1 };
        bool fenced{ false };
        std::uint64_t expiresAtActiveMs{ 0 };
    };

    struct PolicyStateSnapshot
    {
        std::string projectId;
        std::uint64_t approvedEpoch{ 0 };
        ProjectClosureStatus projectClosure{ ProjectClosureStatus::Unknown };
        bool startPermissionActive{ false };
        bool stopHold{ false };
        bool paused{ false };
        bool handoffHoldActive{ false };
        std::wstring canonicalProjectRoot;
        std::wstring stagingRoot;
        std::vector<std::wstring> taskReadScope;
        std::vector<std::wstring> taskWriteScope;
        std::vector<std::wstring> forbiddenPaths;
        std::optional<OperationProfile> operationProfile;
        std::optional<LeasePolicySnapshot> activeLease;
    };

    struct ActionRequest
    {
        MaterialAction action{ MaterialAction::Unknown };
        ActorKind actor{ ActorKind::Unknown };
        CliId cliId{ CliId::Unknown };
        std::string projectId;
        std::uint64_t expectedEpoch{ 0 };
        std::string taskId;
        std::string attemptId;
        std::string leaseId;
        std::uint64_t fencingVersion{ 0 };
        bool requireLease{ true };

        // Filesystem / command targets.
        std::wstring targetPath;
        std::wstring workingDirectory;
        std::wstring commandExecutable;
        std::wstring commandArguments;
        std::string capabilityName;

        // Network target.
        std::string networkHost;
        bool isApprovedWebTool{ false };

        // Publication gate.
        bool validationPassed{ false };

        // Clocks (monotonic active ms and UTC epoch ms).
        std::uint64_t nowActiveMs{ 0 };
        std::uint64_t nowUtcMs{ 0 };
        std::uint64_t wallReauthorizationDeadlineUtcMs{ 0 };
        bool hasWallReauthorizationDeadline{ false };
    };

    struct PolicyDecision
    {
        bool allowed{ false };
        ErrorCode errorCode{ ErrorCode::PolicyDenied };
        RetryKind retryKind{ RetryKind::Never };
        std::string reasonCode;
        std::string messageEn;
        std::string sourceOwner{ "PolicyEngine" };
    };

    class PolicyEngine
    {
    public:
        static PolicyDecision Evaluate(ActionRequest const& request, PolicyStateSnapshot const& state);

        // Validates OperationProfile confinement mode, proven status, and OS network
        // isolation compatibility (shared by Evaluate and Layer 4 adapters).
        static PolicyDecision ValidateConfinementPolicy(
            OperationProfile const& profile,
            ActorKind actor,
            MaterialAction action);

        // Lexical Windows path helpers exposed so WorkspaceManager and PolicyEngine
        // apply identical boundary-aware containment rules.
        static bool HasUnsafeLexicalPathSyntax(std::wstring const& path);
        static std::wstring NormalizeWindowsPathForComparison(std::wstring path);
        static bool IsPathWithinPrefix(std::wstring const& candidatePath, std::wstring const& rootPrefix);
    };
}
