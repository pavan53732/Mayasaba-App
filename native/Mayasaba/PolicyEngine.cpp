#include "PolicyEngine.h"

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <sstream>

namespace mayasaba::policy
{
    namespace
    {
        PolicyDecision AllowDecision()
        {
            PolicyDecision d;
            d.allowed = true;
            d.errorCode = ErrorCode::None;
            d.retryKind = RetryKind::SafeIdenticalReplay;
            d.reasonCode = "AUTHORIZED";
            d.messageEn = "Action authorized under current policy, epoch, lease fence, and profile.";
            return d;
        }

        PolicyDecision Deny(ErrorCode code, RetryKind retry, std::string reasonCode, std::string messageEn)
        {
            PolicyDecision d;
            d.allowed = false;
            d.errorCode = code;
            d.retryKind = retry;
            d.reasonCode = std::move(reasonCode);
            d.messageEn = std::move(messageEn);
            return d;
        }

        std::wstring ToLowerWide(std::wstring value)
        {
            for (wchar_t& ch : value)
            {
                ch = static_cast<wchar_t>(std::towlower(ch));
            }
            return value;
        }

        std::string ToLowerAscii(std::string value)
        {
            for (char& ch : value)
            {
                if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
            }
            return value;
        }

        std::string WideToAsciiLossy(std::wstring const& input)
        {
            std::string out;
            out.reserve(input.size());
            for (wchar_t ch : input)
            {
                out.push_back(ch >= 0 && ch < 128 ? static_cast<char>(ch) : '?');
            }
            return out;
        }

        bool IsAllowedAction(OperationProfile const& profile, MaterialAction action)
        {
            return std::find(profile.allowedActions.begin(), profile.allowedActions.end(), action) !=
                profile.allowedActions.end();
        }

        bool MatchesAnyPrefix(std::wstring const& target, std::vector<std::wstring> const& prefixes)
        {
            for (auto const& prefix : prefixes)
            {
                if (!prefix.empty() && PolicyEngine::IsPathWithinPrefix(target, prefix))
                {
                    return true;
                }
            }
            return false;
        }

        std::vector<std::wstring> TokenizeArguments(std::wstring const& args)
        {
            std::vector<std::wstring> tokens;
            std::wstring current;
            bool inQuotes = false;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                wchar_t const c = args[i];
                if (c == L'"')
                {
                    inQuotes = !inQuotes;
                    continue;
                }
                if (!inQuotes && (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n'))
                {
                    if (!current.empty())
                    {
                        tokens.push_back(std::move(current));
                        current.clear();
                    }
                    continue;
                }
                current.push_back(c);
            }
            if (!current.empty())
            {
                tokens.push_back(std::move(current));
            }
            return tokens;
        }

        std::wstring FlagStemLower(std::wstring token)
        {
            token = ToLowerWide(std::move(token));
            auto const eq = token.find(L'=');
            if (eq != std::wstring::npos)
            {
                token.resize(eq);
            }
            return token;
        }

        bool ContainsReservedDeviceSegment(std::wstring const& normalized)
        {
            static wchar_t const* const kReserved[] = {
                L"con", L"prn", L"aux", L"nul",
                L"com1", L"com2", L"com3", L"com4", L"com5", L"com6", L"com7", L"com8", L"com9",
                L"lpt1", L"lpt2", L"lpt3", L"lpt4", L"lpt5", L"lpt6", L"lpt7", L"lpt8", L"lpt9"
            };
            std::size_t start = 0;
            while (start < normalized.size())
            {
                auto end = normalized.find(L'\\', start);
                if (end == std::wstring::npos) end = normalized.size();
                std::wstring segment = normalized.substr(start, end - start);
                if (!segment.empty())
                {
                    auto dot = segment.find(L'.');
                    if (dot != std::wstring::npos) segment.resize(dot);
                    std::wstring lower = ToLowerWide(std::move(segment));
                    for (auto const* res : kReserved)
                    {
                        if (lower == res) return true;
                    }
                }
                start = end + 1;
            }
            return false;
        }

        // Canonical host form used for BOTH allowlist and denylist matching. A
        // deny list is only a boundary if every spelling of the same host
        // reaches it: a port ("evil.com:443") or a root dot ("evil.com.")
        // changes raw suffix arithmetic, and a non-match on a deny list is an
        // allow. Exactly one trailing dot is removed, so "evil.com.." stays
        // distinct instead of being normalized into a match.
        std::string CanonicalizeHost(std::string host)
        {
            host = ToLowerAscii(std::move(host));

            // Accept a URL-shaped value by discarding its scheme.
            auto const schemeEnd = host.find("://");
            if (schemeEnd != std::string::npos)
            {
                host.erase(0, schemeEnd + 3);
            }

            // Strip the port. A bracketed IPv6 literal keeps its brackets so
            // its own colons are not mistaken for a port separator, and an
            // unbracketed IPv6 address (multiple colons) is left intact.
            if (!host.empty() && host.front() == '[')
            {
                auto const close = host.find(']');
                if (close != std::string::npos)
                {
                    host.resize(close + 1);
                }
            }
            else
            {
                auto const colon = host.find(':');
                if (colon != std::string::npos && host.find(':', colon + 1) == std::string::npos)
                {
                    host.resize(colon);
                }
            }

            if (!host.empty() && host.back() == '.')
            {
                host.pop_back();
            }
            return host;
        }

        bool HostMatchesPattern(std::string const& host, std::string pattern)
        {
            std::string const canonicalHost = CanonicalizeHost(host);
            pattern = CanonicalizeHost(std::move(pattern));
            if (pattern.empty() || canonicalHost.empty()) return false;
            if (pattern.front() == '.')
            {
                return canonicalHost.size() > pattern.size() &&
                    canonicalHost.compare(canonicalHost.size() - pattern.size(), pattern.size(), pattern) == 0;
            }
            if (canonicalHost == pattern) return true;
            if (canonicalHost.size() > pattern.size() + 1 &&
                canonicalHost[canonicalHost.size() - pattern.size() - 1] == '.' &&
                canonicalHost.compare(canonicalHost.size() - pattern.size(), pattern.size(), pattern) == 0)
            {
                return true;
            }
            return false;
        }
    }

    char const* CliIdName(CliId cli) noexcept
    {
        switch (cli)
        {
        case CliId::Unknown: return "UNKNOWN";
        case CliId::HermesAgent: return "HERMES_AGENT";
        case CliId::KiloCode: return "KILO_CODE";
        case CliId::ClaudeCode: return "CLAUDE_CODE";
        }
        return "UNKNOWN";
    }

    char const* ErrorCodeName(ErrorCode code) noexcept
    {
        switch (code)
        {
        case ErrorCode::None: return "NONE";
        case ErrorCode::SchemaInvalid: return "SCHEMA_INVALID";
        case ErrorCode::AuthorityMissing: return "AUTHORITY_MISSING";
        case ErrorCode::AuthorityStale: return "AUTHORITY_STALE";
        case ErrorCode::AuthorityRevoked: return "AUTHORITY_REVOKED";
        case ErrorCode::PolicyDenied: return "POLICY_DENIED";
        case ErrorCode::ProjectMismatch: return "PROJECT_MISMATCH";
        case ErrorCode::EpochMismatch: return "EPOCH_MISMATCH";
        case ErrorCode::StaleVersion: return "STALE_VERSION";
        case ErrorCode::IllegalState: return "ILLEGAL_STATE";
        case ErrorCode::PreconditionFailed: return "PRECONDITION_FAILED";
        case ErrorCode::DeadlineExpired: return "DEADLINE_EXPIRED";
        case ErrorCode::ConfinementUnproven: return "CONFINEMENT_UNPROVEN";
        case ErrorCode::PathIdentityUnsafe: return "PATH_IDENTITY_UNSAFE";
        case ErrorCode::CapabilityUnavailable: return "CAPABILITY_UNAVAILABLE";
        case ErrorCode::ConflictingUserEdit: return "CONFLICTING_USER_EDIT";
        case ErrorCode::InstanceOwnershipConflict: return "INSTANCE_OWNERSHIP_CONFLICT";
        case ErrorCode::InternalError: return "INTERNAL_ERROR";
        }
        return "INTERNAL_ERROR";
    }

    bool PolicyEngine::HasUnsafeLexicalPathSyntax(std::wstring const& path)
    {
        if (path.empty()) return true;

        // Reject embedded NUL or control characters.
        for (wchar_t ch : path)
        {
            if (ch < 32) return true;
        }

        // Reject UNC, device namespace, or extended-length prefixes supplied by untrusted callers.
        if (path.rfind(L"\\\\", 0) == 0 || path.rfind(L"//", 0) == 0)
        {
            return true;
        }

        // Convert '/' to '\' to inspect segments uniformly.
        std::wstring slashed = path;
        std::replace(slashed.begin(), slashed.end(), L'/', L'\\');

        // Reject relative paths lacking a drive root (e.g. C:\...) or containing ':' after index 1 (ADS).
        if (slashed.size() < 3 || !std::iswalpha(slashed[0]) || slashed[1] != L':' || slashed[2] != L'\\')
        {
            return true;
        }
        if (slashed.find(L':', 2) != std::wstring::npos)
        {
            return true;
        }

        // Reject '.' or '..' traversal segments anywhere in the path.
        std::size_t pos = 3;
        while (pos <= slashed.size())
        {
            auto next = slashed.find(L'\\', pos);
            if (next == std::wstring::npos) next = slashed.size();
            std::wstring seg = slashed.substr(pos, next - pos);
            if (seg == L"." || seg == L"..")
            {
                return true;
            }
            if (next == slashed.size()) break;
            pos = next + 1;
        }

        if (ContainsReservedDeviceSegment(slashed))
        {
            return true;
        }

        return false;
    }

    std::wstring PolicyEngine::NormalizeWindowsPathForComparison(std::wstring path)
    {
        if (path.rfind(L"\\\\?\\", 0) == 0)
        {
            path.erase(0, 4);
        }
        std::replace(path.begin(), path.end(), L'/', L'\\');

        // Collapse duplicate backslashes after drive root.
        std::wstring collapsed;
        collapsed.reserve(path.size());
        for (wchar_t ch : path)
        {
            if (ch == L'\\' && !collapsed.empty() && collapsed.back() == L'\\')
            {
                continue;
            }
            collapsed.push_back(static_cast<wchar_t>(std::towlower(ch)));
        }

        while (collapsed.size() > 3 && collapsed.back() == L'\\')
        {
            collapsed.pop_back();
        }
        return collapsed;
    }

    bool PolicyEngine::IsPathWithinPrefix(std::wstring const& candidatePath, std::wstring const& rootPrefix)
    {
        if (HasUnsafeLexicalPathSyntax(candidatePath) || HasUnsafeLexicalPathSyntax(rootPrefix))
        {
            return false;
        }
        std::wstring const normCandidate = NormalizeWindowsPathForComparison(candidatePath);
        std::wstring const normRoot = NormalizeWindowsPathForComparison(rootPrefix);
        if (normCandidate.empty() || normRoot.empty())
        {
            return false;
        }
        if (normCandidate == normRoot)
        {
            return true;
        }
        if (normRoot.size() == 3 && normRoot[1] == L':' && normRoot[2] == L'\\')
        {
            return normCandidate.rfind(normRoot, 0) == 0;
        }
        // Boundary-aware prefix check prevents sibling escapes such as C:\proj2 matching C:\proj.
        if (normCandidate.size() <= normRoot.size())
        {
            return false;
        }
        return normCandidate.rfind(normRoot, 0) == 0 && normCandidate[normRoot.size()] == L'\\';
    }

    char const* ConfinementObservationName(ConfinementObservation observation) noexcept
    {
        switch (observation)
        {
        case ConfinementObservation::Unobserved: return "UNOBSERVED";
        case ConfinementObservation::RequestedOnly: return "REQUESTED_ONLY";
        case ConfinementObservation::KernelTokenTelemetry: return "KERNEL_TOKEN_TELEMETRY";
        case ConfinementObservation::ControllerStagingJournal: return "CONTROLLER_STAGING_JOURNAL";
        }
        return "UNOBSERVED";
    }

    PolicyDecision PolicyEngine::ValidateConfinementRequest(
        OperationProfile const& profile,
        ActorKind actor,
        MaterialAction action)
    {
        if (profile.profileId.empty())
        {
            return Deny(ErrorCode::PolicyDenied, RetryKind::AfterReconciliation,
                "PROFILE_ID_EMPTY", "OperationProfile identity is empty; failing closed.");
        }
        if (profile.confinementMode == ConfinementMode::Unproven)
        {
            return Deny(ErrorCode::ConfinementUnproven, RetryKind::AfterReconciliation,
                "CONFINEMENT_UNPROVEN", "Execution confinement profile is unproven; admission denied fail-closed.");
        }
        if (actor == ActorKind::Agent &&
            (action == MaterialAction::ExecuteCommand || action == MaterialAction::WriteWorkspace ||
             action == MaterialAction::ReadWorkspace))
        {
            if (profile.requireOsNetworkIsolation && profile.confinementMode != ConfinementMode::AppContainer)
            {
                return Deny(ErrorCode::ConfinementUnproven, RetryKind::AfterReconciliation,
                    "NETWORK_CONFINEMENT_UNPROVEN",
                    "OS-level network isolation requires AppContainer without network capabilities; failing closed.");
            }
            if ((profile.confinementMode == ConfinementMode::RestrictedToken ||
                 profile.confinementMode == ConfinementMode::RestrictedLowIntegrity) &&
                profile.networkPolicy == NetworkPolicy::Denied)
            {
                return Deny(ErrorCode::ConfinementUnproven, RetryKind::AfterReconciliation,
                    "NETWORK_CONFINEMENT_UNPROVEN",
                    "RestrictedToken/RestrictedLowIntegrity does not enforce OS-level network denial; AppContainer is required when network is denied.");
            }
        }
        if (!IsAllowedAction(profile, action))
        {
            return Deny(ErrorCode::PolicyDenied, RetryKind::Never,
                "ACTION_NOT_IN_PROFILE", "Requested material action is not permitted by the bound OperationProfile.");
        }
        // The message is part of the contract: a caller that stores or renders
        // this decision must not be able to read it as an applied-confinement
        // claim. Only ValidateConfinementPolicy, which consumes a recorded
        // observation, may report confinement as established.
        PolicyDecision permit = AllowDecision();
        permit.reasonCode = "CONFINEMENT_REQUEST_ADMISSIBLE";
        permit.messageEn =
            "The requested confinement mechanism is admissible for this action; this decision establishes no applied-mode proof.";
        return permit;
    }

    PolicyDecision PolicyEngine::ValidateConfinementPolicy(
        OperationProfile const& profile,
        ActorKind actor,
        MaterialAction action,
        std::string const& expectedProjectId)
    {
        PolicyDecision const requestDecision = ValidateConfinementRequest(profile, actor, action);
        if (!requestDecision.allowed)
        {
            return requestDecision;
        }

        // A requested mode is not a proof. Everything below refuses unless a
        // recorded observation establishes exactly the declared mode.
        if (!profile.confinementProof.has_value())
        {
            return Deny(ErrorCode::ConfinementUnproven, RetryKind::AfterReconciliation,
                "CONFINEMENT_UNPROVEN",
                "No recorded confinement proof is attached to the OperationProfile; failing closed.");
        }
        ConfinementProof const& proof = *profile.confinementProof;
        if (proof.mode == ConfinementMode::Unproven)
        {
            return Deny(ErrorCode::ConfinementUnproven, RetryKind::AfterReconciliation,
                "CONFINEMENT_UNPROVEN", "The attached confinement proof establishes no mode; failing closed.");
        }
        if (proof.mode != profile.confinementMode)
        {
            return Deny(ErrorCode::ConfinementUnproven, RetryKind::AfterReconciliation,
                "CONFINEMENT_PROOF_MISMATCH",
                "The recorded confinement proof does not match the mode the profile declares; failing closed.");
        }
        if (proof.evidenceId.empty())
        {
            return Deny(ErrorCode::ConfinementUnproven, RetryKind::AfterReconciliation,
                "CONFINEMENT_EVIDENCE_MISSING",
                "The confinement observation names no durable evidence record; failing closed.");
        }
        if (!expectedProjectId.empty() && proof.projectId != expectedProjectId)
        {
            return Deny(ErrorCode::ConfinementUnproven, RetryKind::AfterReconciliation,
                "CONFINEMENT_PROJECT_MISMATCH",
                "The confinement proof was observed for a different project; cross-project reuse is refused.");
        }

        switch (proof.observation)
        {
        case ConfinementObservation::Unobserved:
        case ConfinementObservation::RequestedOnly:
            return Deny(ErrorCode::ConfinementUnproven, RetryKind::AfterReconciliation,
                "CONFINEMENT_UNPROVEN",
                std::string("The confinement proof is ") + ConfinementObservationName(proof.observation) +
                    ": requesting a mode establishes nothing; failing closed.");

        case ConfinementObservation::KernelTokenTelemetry:
            if (proof.mode == ConfinementMode::AppContainer)
            {
                if (!proof.isAppContainer)
                {
                    return Deny(ErrorCode::ConfinementUnproven, RetryKind::AfterReconciliation,
                        "CONFINEMENT_TOKEN_MISMATCH",
                        "The observed process token is not an AppContainer; the declared mode is not what was applied.");
                }
            }
            else if (proof.mode == ConfinementMode::RestrictedLowIntegrity)
            {
                if (!proof.isRestrictedToken || proof.effectiveIntegrityRid != kLowMandatoryIntegrityRid)
                {
                    return Deny(ErrorCode::ConfinementUnproven, RetryKind::AfterReconciliation,
                        "CONFINEMENT_TOKEN_MISMATCH",
                        "The observed process token is not Restricted at Low mandatory integrity; the declared mode is not what was applied.");
                }
            }
            else
            {
                return Deny(ErrorCode::ConfinementUnproven, RetryKind::AfterReconciliation,
                    "CONFINEMENT_OBSERVATION_INSUFFICIENT",
                    "Token telemetry cannot establish this confinement mode; failing closed.");
            }
            break;

        case ConfinementObservation::ControllerStagingJournal:
            // Staging plus a publication journal is integration control for the
            // controller's own publication. It is never containment for an
            // agent process, so it is accepted only for that exact operation.
            if (actor != ActorKind::Controller || action != MaterialAction::PublishToRoot ||
                proof.mode != ConfinementMode::JobObjectPlusStagingWithPathMediation)
            {
                return Deny(ErrorCode::ConfinementUnproven, RetryKind::AfterReconciliation,
                    "CONFINEMENT_OBSERVATION_INSUFFICIENT",
                    "Controller staging and its publication journal establish no agent-process containment; failing closed.");
            }
            break;
        }

        // Name only what this function established: the recorded observation
        // and the mode it matches. Epoch, lease and fencing authority are
        // checked by their own owners in Evaluate, never here.
        PolicyDecision established;
        established.allowed = true;
        established.errorCode = ErrorCode::None;
        established.retryKind = RetryKind::SafeIdenticalReplay;
        established.reasonCode = "CONFINEMENT_OBSERVED";
        established.messageEn = std::string("The recorded confinement observation (") +
            ConfinementObservationName(proof.observation) +
            ") establishes the declared confinement mode for this operation.";
        return established;
    }

    PolicyDecision PolicyEngine::Evaluate(ActionRequest const& request, PolicyStateSnapshot const& state)
    {
        // 1. Fail closed on unknown enum values and missing identities.
        if (request.action == MaterialAction::Unknown)
        {
            return Deny(ErrorCode::SchemaInvalid, RetryKind::Never,
                "UNKNOWN_ACTION", "Unknown material action; failing closed.");
        }
        if (request.actor == ActorKind::Unknown)
        {
            return Deny(ErrorCode::SchemaInvalid, RetryKind::Never,
                "UNKNOWN_ACTOR", "Unknown actor identity; failing closed.");
        }
        if (request.actor == ActorKind::Agent && request.cliId == CliId::Unknown)
        {
            return Deny(ErrorCode::SchemaInvalid, RetryKind::Never,
                "UNKNOWN_CLI", "Agent action requires an explicit registered CLI identity.");
        }
        if (request.projectId.empty() || state.projectId.empty())
        {
            return Deny(ErrorCode::AuthorityMissing, RetryKind::AfterUserAction,
                "PROJECT_UNBOUND", "Project identity is missing; material actions require a bound project.");
        }
        if (request.projectId != state.projectId)
        {
            return Deny(ErrorCode::ProjectMismatch, RetryKind::Never,
                "PROJECT_MISMATCH", "Action project identity does not match the active project.");
        }

        // 2. Project lifecycle closure, Stop/Pause holds, and Start permission.
        if (state.projectClosure != ProjectClosureStatus::Open)
        {
            return Deny(ErrorCode::IllegalState, RetryKind::AfterUserAction,
                "PROJECT_NOT_OPEN", "Project is not open; explicit Reopen Project is required before material actions.");
        }
        if (state.stopHold)
        {
            return Deny(ErrorCode::AuthorityRevoked, RetryKind::AfterUserAction,
                "STOP_HOLD_ACTIVE", "Project Stop hold is active; material actions are denied until explicit Start.");
        }
        if (state.paused)
        {
            return Deny(ErrorCode::IllegalState, RetryKind::AfterUserAction,
                "PROJECT_PAUSED", "Project is paused; material actions are denied until explicit Resume.");
        }
        if (request.actor == ActorKind::Agent && !state.startPermissionActive)
        {
            return Deny(ErrorCode::AuthorityMissing, RetryKind::AfterUserAction,
                "START_PERMISSION_REQUIRED", "Run-scoped Start permission is not active for this project.");
        }
        if (request.actor == ActorKind::Agent && state.handoffHoldActive)
        {
            return Deny(ErrorCode::IllegalState, RetryKind::AfterReconciliation,
                "HANDOFF_HOLD_ACTIVE", "Orchestrator session handoff scheduling hold is active; action denied until handoff completes.");
        }

        // 3. Approved epoch and wall reauthorization gate.
        if (state.approvedEpoch == 0)
        {
            return Deny(ErrorCode::AuthorityMissing, RetryKind::AfterUserAction,
                "EPOCH_UNINITIALIZED", "Project approved epoch is uninitialized; failing closed.");
        }
        if (request.expectedEpoch != state.approvedEpoch)
        {
            return Deny(ErrorCode::EpochMismatch, RetryKind::AfterReconciliation,
                "EPOCH_MISMATCH", "Request approvedEpoch does not match the current project approvedEpoch.");
        }
        if (request.hasWallReauthorizationDeadline)
        {
            // A declared deadline with an unspecified clock fails closed: a
            // zero "now" satisfies `now > deadline` as false, which would
            // otherwise read as "before the deadline".
            if (request.nowUtcMs == 0 || request.wallReauthorizationDeadlineUtcMs == 0)
            {
                return Deny(ErrorCode::AuthorityMissing, RetryKind::AfterReconciliation,
                    "WALL_REAUTHORIZATION_UNSPECIFIED",
                    "Wall reauthorization is declared but the current time or deadline is unspecified; failing closed.");
            }
            if (request.nowUtcMs > request.wallReauthorizationDeadlineUtcMs)
            {
                return Deny(ErrorCode::AuthorityStale, RetryKind::AfterUserAction,
                    "WALL_REAUTHORIZATION_EXPIRED", "24-hour wall reauthorization bound has expired; reconcile authority before continuing.");
            }
        }

        // 4. OperationProfile and confinement enforcement.
        if (!state.operationProfile.has_value())
        {
            return Deny(ErrorCode::PolicyDenied, RetryKind::AfterReconciliation,
                "PROFILE_MISSING", "No OperationProfile is bound; failing closed.");
        }
        OperationProfile const& profile = *state.operationProfile;
        {
            PolicyDecision const confDecision =
                ValidateConfinementPolicy(profile, request.actor, request.action, state.projectId);
            if (!confDecision.allowed)
            {
                return confDecision;
            }
        }

        // 5. Controller-only publication boundary.
        if (request.action == MaterialAction::PublishToRoot)
        {
            if (request.actor != ActorKind::Controller)
            {
                return Deny(ErrorCode::PolicyDenied, RetryKind::Never,
                    "AGENT_PUBLISH_FORBIDDEN", "Agents cannot publish directly to the canonical project root.");
            }
            if (!request.validationPassed)
            {
                return Deny(ErrorCode::PreconditionFailed, RetryKind::AfterReconciliation,
                    "VALIDATION_REQUIRED", "Publication to canonical project root requires verified acceptance validation.");
            }
        }

        // 6. Lease and monotonic fencingVersion enforcement.
        bool const needsLease = request.requireLease ||
            request.actor == ActorKind::Agent ||
            request.action == MaterialAction::WriteWorkspace ||
            request.action == MaterialAction::ExecuteCommand;

        if (needsLease)
        {
            if (!state.activeLease.has_value())
            {
                return Deny(ErrorCode::AuthorityMissing, RetryKind::AfterReconciliation,
                    "LEASE_MISSING", "No active task lease is present for this material action.");
            }
            LeasePolicySnapshot const& lease = *state.activeLease;
            if (lease.projectId != state.projectId)
            {
                return Deny(ErrorCode::ProjectMismatch, RetryKind::Never,
                    "LEASE_PROJECT_MISMATCH", "Lease project identity does not match the active project.");
            }
            if (lease.approvedEpoch != state.approvedEpoch)
            {
                return Deny(ErrorCode::EpochMismatch, RetryKind::AfterReconciliation,
                    "LEASE_EPOCH_MISMATCH", "Lease epoch is stale relative to the current approved project epoch.");
            }
            if (lease.status == LeasePolicyStatus::Expired)
            {
                return Deny(ErrorCode::DeadlineExpired, RetryKind::AfterReconciliation,
                    "LEASE_EXPIRED", "Task lease has expired; material action denied.");
            }
            if (lease.status == LeasePolicyStatus::Revoking || lease.status == LeasePolicyStatus::Revoked || lease.fenced)
            {
                return Deny(ErrorCode::AuthorityRevoked, RetryKind::Never,
                    "LEASE_REVOKED", "Task lease has been fenced or revoked; stale actor action denied.");
            }
            if (lease.status != LeasePolicyStatus::Active)
            {
                return Deny(ErrorCode::IllegalState, RetryKind::AfterReconciliation,
                    "LEASE_NOT_ACTIVE", "Task lease is not in ACTIVE state; failing closed.");
            }
            if (request.taskId != lease.taskId || request.attemptId != lease.attemptId || request.leaseId != lease.leaseId)
            {
                return Deny(ErrorCode::AuthorityStale, RetryKind::Never,
                    "LEASE_IDENTITY_MISMATCH", "Task, attempt, or lease identity does not match the active lease.");
            }
            if (request.actor == ActorKind::Agent && request.cliId != lease.assignedCli)
            {
                return Deny(ErrorCode::PolicyDenied, RetryKind::Never,
                    "LEASE_OWNER_MISMATCH", "Requesting CLI does not hold the active task lease.");
            }
            if (request.fencingVersion == 0 ||
                request.fencingVersion != lease.fencingVersion ||
                request.fencingVersion < lease.minimumAcceptedFencingVersion)
            {
                return Deny(ErrorCode::StaleVersion, RetryKind::Never,
                    "STALE_FENCING_VERSION", "Request fencingVersion is stale or does not match the current lease fence.");
            }
            // A zero active deadline is an absent bound, not an unbounded lease.
            // Refuse it unless the snapshot explicitly says the lease has no
            // active-time expiry; a non-zero deadline always governs.
            if (lease.expiresAtActiveMs == 0 && !lease.noActiveExpiry)
            {
                return Deny(ErrorCode::AuthorityMissing, RetryKind::AfterReconciliation,
                    "LEASE_DEADLINE_UNSPECIFIED",
                    "Active lease carries no active-time deadline and no explicit no-expiry fact; failing closed.");
            }
            if (lease.expiresAtActiveMs > 0 && request.nowActiveMs >= lease.expiresAtActiveMs)
            {
                return Deny(ErrorCode::DeadlineExpired, RetryKind::AfterReconciliation,
                    "LEASE_DEADLINE_EXPIRED", "Lease active-time window has elapsed; action denied pending renewal or expiry.");
            }
            if (profile.maxActiveMs > 0 && lease.expiresAtActiveMs > 0 &&
                request.nowActiveMs > lease.expiresAtActiveMs)
            {
                return Deny(ErrorCode::DeadlineExpired, RetryKind::AfterReconciliation,
                    "PROFILE_DEADLINE_EXPIRED", "OperationProfile active-time bound exceeded.");
            }
        }

        // 7. Path containment and canonical root protection.
        if (request.action == MaterialAction::ReadWorkspace ||
            request.action == MaterialAction::WriteWorkspace ||
            request.action == MaterialAction::PublishToRoot)
        {
            if (HasUnsafeLexicalPathSyntax(request.targetPath))
            {
                return Deny(ErrorCode::PathIdentityUnsafe, RetryKind::Never,
                    "UNSAFE_PATH_SYNTAX", "Target path contains relative traversal, UNC/device prefix, ADS, or reserved Windows name.");
            }
            if (MatchesAnyPrefix(request.targetPath, profile.forbiddenPaths) ||
                MatchesAnyPrefix(request.targetPath, state.forbiddenPaths))
            {
                return Deny(ErrorCode::PolicyDenied, RetryKind::Never,
                    "FORBIDDEN_PATH", "Target path lies inside an explicitly forbidden path boundary.");
            }

            if (request.action == MaterialAction::WriteWorkspace)
            {
                if (state.stagingRoot.empty() || HasUnsafeLexicalPathSyntax(state.stagingRoot))
                {
                    return Deny(ErrorCode::ConfinementUnproven, RetryKind::AfterReconciliation,
                        "STAGING_ROOT_INVALID", "Isolated staging root is missing or unsafe.");
                }
                if (!state.canonicalProjectRoot.empty() &&
                    (IsPathWithinPrefix(state.stagingRoot, state.canonicalProjectRoot) ||
                     IsPathWithinPrefix(state.canonicalProjectRoot, state.stagingRoot)))
                {
                    // Concurrent agents must never write to canonical project root or an overlapping path.
                    if (request.actor == ActorKind::Agent)
                    {
                        return Deny(ErrorCode::ConfinementUnproven, RetryKind::AfterReconciliation,
                            "STAGING_OVERLAPS_CANONICAL_ROOT", "Staging workspace overlaps canonical project root; isolated staging required.");
                    }
                }
                if (request.actor == ActorKind::Agent &&
                    !state.canonicalProjectRoot.empty() &&
                    IsPathWithinPrefix(request.targetPath, state.canonicalProjectRoot))
                {
                    return Deny(ErrorCode::PolicyDenied, RetryKind::Never,
                        "DIRECT_CANONICAL_WRITE_FORBIDDEN", "Agents cannot write directly to the canonical project root.");
                }
                if (!IsPathWithinPrefix(request.targetPath, state.stagingRoot))
                {
                    return Deny(ErrorCode::PathIdentityUnsafe, RetryKind::Never,
                        "WRITE_OUTSIDE_STAGING", "Target write path escapes the isolated task staging workspace.");
                }
                if (!profile.allowedWriteRoots.empty() && !MatchesAnyPrefix(request.targetPath, profile.allowedWriteRoots))
                {
                    return Deny(ErrorCode::PolicyDenied, RetryKind::Never,
                        "WRITE_OUTSIDE_PROFILE_SCOPE", "Target write path is outside OperationProfile allowed write roots.");
                }
                if (!state.taskWriteScope.empty() && !MatchesAnyPrefix(request.targetPath, state.taskWriteScope))
                {
                    return Deny(ErrorCode::PolicyDenied, RetryKind::Never,
                        "WRITE_OUTSIDE_TASK_SCOPE", "Target write path exceeds the task contract writeScope.");
                }
            }
            else if (request.action == MaterialAction::ReadWorkspace)
            {
                bool const inStaging = !state.stagingRoot.empty() && IsPathWithinPrefix(request.targetPath, state.stagingRoot);
                bool const inCanonical = !state.canonicalProjectRoot.empty() && IsPathWithinPrefix(request.targetPath, state.canonicalProjectRoot);
                bool const inProfileRead = MatchesAnyPrefix(request.targetPath, profile.allowedReadRoots);
                bool const inRuntimeException = MatchesAnyPrefix(request.targetPath, profile.explicitRuntimeConfigExceptions);

                if (!inStaging && !inCanonical && !inProfileRead && !inRuntimeException)
                {
                    return Deny(ErrorCode::PolicyDenied, RetryKind::Never,
                        "READ_OUTSIDE_AUTHORIZED_ROOT", "Unapproved outside-root read denied by policy.");
                }
                if (!inRuntimeException && !state.taskReadScope.empty() &&
                    !inStaging && !MatchesAnyPrefix(request.targetPath, state.taskReadScope))
                {
                    return Deny(ErrorCode::PolicyDenied, RetryKind::Never,
                        "READ_OUTSIDE_TASK_SCOPE", "Target read path is outside the task contract readScope.");
                }
            }
            else if (request.action == MaterialAction::PublishToRoot)
            {
                if (state.canonicalProjectRoot.empty() || HasUnsafeLexicalPathSyntax(state.canonicalProjectRoot))
                {
                    return Deny(ErrorCode::PathIdentityUnsafe, RetryKind::AfterReconciliation,
                        "CANONICAL_ROOT_UNSAFE", "Canonical project root is missing or unsafe.");
                }
                if (!IsPathWithinPrefix(request.targetPath, state.canonicalProjectRoot))
                {
                    return Deny(ErrorCode::PathIdentityUnsafe, RetryKind::Never,
                        "PUBLISH_OUTSIDE_CANONICAL_ROOT", "Publication target escapes the canonical project root.");
                }
            }
        }

        // 8. Command execution: working directory, capability, prohibited tools, and bypass flags.
        if (request.action == MaterialAction::ExecuteCommand)
        {
            if (request.commandExecutable.empty())
            {
                return Deny(ErrorCode::SchemaInvalid, RetryKind::Never,
                    "EMPTY_EXECUTABLE", "Command execution request must name an explicit executable path.");
            }
            if (request.workingDirectory.empty() || HasUnsafeLexicalPathSyntax(request.workingDirectory))
            {
                return Deny(ErrorCode::PathIdentityUnsafe, RetryKind::Never,
                    "UNSAFE_WORKING_DIRECTORY", "Command working directory is empty or contains unsafe path syntax.");
            }
            if (request.actor == ActorKind::Agent)
            {
                if (!state.canonicalProjectRoot.empty() &&
                    IsPathWithinPrefix(request.workingDirectory, state.canonicalProjectRoot))
                {
                    return Deny(ErrorCode::PolicyDenied, RetryKind::Never,
                        "AGENT_CWD_CANONICAL_ROOT_FORBIDDEN", "Agent commands cannot execute with canonical project root as working directory.");
                }
                if (state.stagingRoot.empty() || !IsPathWithinPrefix(request.workingDirectory, state.stagingRoot))
                {
                    return Deny(ErrorCode::PathIdentityUnsafe, RetryKind::Never,
                        "CWD_OUTSIDE_STAGING", "Agent command working directory must stay inside the isolated staging workspace.");
                }
            }

            if (profile.allowedCapabilities.empty())
            {
                return Deny(ErrorCode::CapabilityUnavailable, RetryKind::Never,
                    "NO_ALLOWED_CAPABILITIES", "OperationProfile defines no allowed command capabilities; failing closed.");
            }
            if (request.capabilityName.empty() ||
                std::find(profile.allowedCapabilities.begin(), profile.allowedCapabilities.end(), request.capabilityName) ==
                    profile.allowedCapabilities.end())
            {
                return Deny(ErrorCode::CapabilityUnavailable, RetryKind::Never,
                    "CAPABILITY_NOT_AUTHORIZED", "Requested command capability is not authorized in the OperationProfile.");
            }

            std::filesystem::path exePath(request.commandExecutable);
            std::string const exeBaseLower = ToLowerAscii(WideToAsciiLossy(exePath.filename().wstring()));
            std::string const exeFullLower = ToLowerAscii(WideToAsciiLossy(request.commandExecutable));
            static char const* const kBuiltinProhibitedTools[] = { "runas.exe", "runas", "psexec.exe", "psexec" };
            for (auto const* forbidden : kBuiltinProhibitedTools)
            {
                if (exeBaseLower == forbidden)
                {
                    return Deny(ErrorCode::PolicyDenied, RetryKind::Never,
                        "PROHIBITED_TOOL", "Privilege-escalation or remote-execution tool is prohibited.");
                }
            }
            for (auto const& tool : profile.prohibitedTools)
            {
                std::string const lowerTool = ToLowerAscii(tool);
                if (!lowerTool.empty() && (exeBaseLower == lowerTool || exeFullLower == lowerTool))
                {
                    return Deny(ErrorCode::PolicyDenied, RetryKind::Never,
                        "PROHIBITED_TOOL", "Executable is explicitly prohibited by OperationProfile.");
                }
            }

            auto const tokens = TokenizeArguments(request.commandArguments);
            static wchar_t const* const kBuiltinBypassFlags[] = {
                L"--dangerously-skip-permissions",
                L"--yolo",
                L"--bypass-sandbox",
                L"--no-sandbox",
                L"--disable-sandbox",
                L"--no-verify",
                L"--allow-all-tools",
                L"--trust-all"
            };
            static wchar_t const* const kBuiltinModelOverrideFlags[] = {
                L"--model",
                L"-m",
                L"--provider",
                L"--api-key",
                L"--openai-api-key",
                L"--anthropic-api-key",
                L"--base-url",
                L"--endpoint"
            };

            for (auto const& token : tokens)
            {
                std::wstring const stem = FlagStemLower(token);
                if (profile.forbidBypassFlags)
                {
                    for (auto const* flag : kBuiltinBypassFlags)
                    {
                        if (stem == flag)
                        {
                            return Deny(ErrorCode::PolicyDenied, RetryKind::Never,
                                "PROHIBITED_BYPASS_FLAG", "Sandbox/permission bypass flag is prohibited by Mayasaba policy.");
                        }
                    }
                }
                if (profile.forbidModelOverrideFlags)
                {
                    for (auto const* flag : kBuiltinModelOverrideFlags)
                    {
                        if (stem == flag)
                        {
                            return Deny(ErrorCode::PolicyDenied, RetryKind::Never,
                                "PROHIBITED_MODEL_OVERRIDE_FLAG", "Model, provider, or credential override flags are prohibited; user owns CLI configuration.");
                        }
                    }
                }
                for (auto const& customFlag : profile.prohibitedFlags)
                {
                    std::wstring const lowerCustom = ToLowerWide(std::wstring(customFlag.begin(), customFlag.end()));
                    if (!lowerCustom.empty() && stem == lowerCustom)
                    {
                        return Deny(ErrorCode::PolicyDenied, RetryKind::Never,
                            "PROHIBITED_PROFILE_FLAG", "Argument flag is prohibited by the OperationProfile.");
                    }
                }
            }
        }

        // 9. Network access policy check.
        if (request.action == MaterialAction::NetworkAccess)
        {
            if (profile.networkPolicy == NetworkPolicy::Denied)
            {
                return Deny(ErrorCode::PolicyDenied, RetryKind::Never,
                    "NETWORK_DENIED", "Network access is denied by the bound OperationProfile.");
            }
            if (request.networkHost.empty())
            {
                return Deny(ErrorCode::SchemaInvalid, RetryKind::Never,
                    "NETWORK_HOST_MISSING", "Network access requires an explicit target host.");
            }
            std::string const hostLower = ToLowerAscii(request.networkHost);
            for (auto const& blocked : profile.prohibitedNetworkHosts)
            {
                if (HostMatchesPattern(hostLower, ToLowerAscii(blocked)))
                {
                    return Deny(ErrorCode::PolicyDenied, RetryKind::Never,
                        "NETWORK_HOST_PROHIBITED", "Target network host is explicitly prohibited.");
                }
            }
            if (profile.networkPolicy == NetworkPolicy::ApprovedWebToolsOnly)
            {
                if (!request.isApprovedWebTool)
                {
                    return Deny(ErrorCode::PolicyDenied, RetryKind::Never,
                        "UNAPPROVED_NETWORK_TOOL", "Only approved native web search/fetch tools may access the network under this profile.");
                }
                if (request.capabilityName.empty() ||
                    std::find(profile.allowedCapabilities.begin(), profile.allowedCapabilities.end(), request.capabilityName) ==
                        profile.allowedCapabilities.end())
                {
                    return Deny(ErrorCode::CapabilityUnavailable, RetryKind::Never,
                        "WEB_TOOL_CAPABILITY_MISSING", "Requested web tool capability is not in allowedCapabilities.");
                }
            }
            if (!profile.allowedNetworkHosts.empty())
            {
                bool matched = false;
                for (auto const& allowed : profile.allowedNetworkHosts)
                {
                    if (HostMatchesPattern(hostLower, ToLowerAscii(allowed)))
                    {
                        matched = true;
                        break;
                    }
                }
                if (!matched)
                {
                    return Deny(ErrorCode::PolicyDenied, RetryKind::Never,
                        "NETWORK_HOST_NOT_ALLOWLISTED", "Target network host is not in the OperationProfile allowlist.");
                }
            }
            else if (profile.networkPolicy == NetworkPolicy::ExplicitAllowlist)
            {
                return Deny(ErrorCode::PolicyDenied, RetryKind::Never,
                    "EMPTY_NETWORK_ALLOWLIST", "ExplicitAllowlist network policy has an empty host allowlist; failing closed.");
            }
        }

        return AllowDecision();
    }
}
