#pragma once
// UXE-06: Task Dependency View -- backend materialization and read-only projection.
//
// This header is the presentation layer above the durable task rows owned by the
// Task/DAG Engine and SQLite Storage. It answers two questions for a details
// surface:
//
//   1. Materialization: given the authorized plan revision's dependency edges,
//      what exactly goes into TaskRecord::dependenciesJson?
//   2. Projection: given loaded task, lease, validation, evidence and delivery
//      rows, what can be stated about each task's dependencies, blockers and
//      eligibility?
//
// It decides nothing. Readiness is the Task/DAG Engine's; lease admission is the
// Task/DAG Engine's plus the Policy Engine's; requirement links belong to the
// Requirement service. Every function here is pure -- no IO, no SQLite, no
// WinRT, no window state -- so it is natively testable without creating a window.
//
// ABSENCE IS STATED, NEVER INFERRED. A dependency list that cannot be read is a
// blocker with a reason, never "no dependencies". A task whose objective text
// was not recorded says so; it is not left blank and no text is invented for it.
//
// The accessible linear list (AccessibleLinearRows) is the primary
// representation. GraphEdges() is an optional companion for a visual graph; a
// graph is never the only representation.

#include "Storage.h"

#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mayasaba::taskview
{
    // ------------------------------------------------------------------
    // 1. Materialization from the authorized plan revision
    // ------------------------------------------------------------------

    // Bounds shared by the materializer and the reader, so a list this code
    // writes is always a list this code can read back.
    constexpr std::size_t kMaxDependencyIdBytes = 200;
    constexpr std::size_t kMaxDependencyEntries = 1024;
    constexpr std::size_t kMaxDependencyListBytes = 64u << 10;

    struct DependencyMaterialization
    {
        bool applied{ false };
        std::string dependenciesJson;
        std::string problemEn;
    };

    // Serializes the authorized plan revision's dependency identities into the
    // canonical durable form: sorted, de-duplicated and quoted.
    //
    // The order is not cosmetic. PlanSyncService::ComputeTaskContractDigest
    // hashes dependency_task_ids through the same sorted-unique array, so this
    // is the only spelling that can be checked against the task's stored
    // taskContractDigest. A duplicate is not a second edge, so collapsing it
    // removes no dependency; every distinct identity is preserved, including a
    // self-reference, which is kept so the Task/DAG Engine's validator can
    // reject it instead of having it silently disappear here.
    //
    // An empty identity, or one containing a control character, cannot be
    // represented in the durable JSON list. That is a refusal (applied=false),
    // never an empty list: recording "[]" would claim the task has no
    // dependencies when the plan said otherwise. On refusal `task` is untouched.
    //
    // Only dependenciesJson is written. Identity, state, scope and lease fields
    // stay with their existing owner.
    inline DependencyMaterialization ApplyPlanDependencies(
        TaskRecord& task, std::vector<std::string> const& planDependencyTaskIds)
    {
        std::vector<std::string> ids = planDependencyTaskIds;
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());

        if (ids.size() > kMaxDependencyEntries)
        {
            DependencyMaterialization refusal;
            refusal.problemEn = "The authorized plan declares more dependency identities than can be recorded "
                "and read back; no dependency list was recorded.";
            return refusal;
        }

        std::string json = "[";
        for (std::size_t i = 0; i < ids.size(); ++i)
        {
            std::string const& id = ids[i];
            if (id.empty())
            {
                DependencyMaterialization refusal;
                refusal.problemEn =
                    "The authorized plan contains an empty dependency identity; no dependency list was recorded.";
                return refusal;
            }
            if (id.size() > kMaxDependencyIdBytes)
            {
                DependencyMaterialization refusal;
                refusal.problemEn =
                    "The authorized plan contains an over-long dependency identity; no dependency list was recorded.";
                return refusal;
            }
            for (unsigned char const c : id)
            {
                if (c < 0x20)
                {
                    DependencyMaterialization refusal;
                    refusal.problemEn =
                        "The authorized plan contains a dependency identity with a control character; "
                        "no dependency list was recorded.";
                    return refusal;
                }
            }
            if (i > 0) json += ',';
            json += '"';
            for (char const c : id)
            {
                if (c == '"' || c == '\\') json += '\\';
                json += c;
            }
            json += '"';
        }
        json += ']';
        if (json.size() > kMaxDependencyListBytes)
        {
            DependencyMaterialization refusal;
            refusal.problemEn =
                "The authorized plan's dependency list exceeds its byte bound; no dependency list was recorded.";
            return refusal;
        }

        DependencyMaterialization out;
        out.applied = true;
        out.dependenciesJson = json;
        task.dependenciesJson = std::move(json);
        return out;
    }

    // ------------------------------------------------------------------
    // 2. Reading the durable dependency list
    // ------------------------------------------------------------------

    struct DependencyList
    {
        std::vector<std::string> taskIds;
        bool readable{ true };
        std::string problemEn;
    };

    // Strict bounded reader for TaskRecord::dependenciesJson. It accepts exactly
    // a JSON array of strings and nothing else: a non-string entry, trailing
    // content, an unterminated string, an unsupported escape or an over-bound
    // list is reported unreadable with every identity discarded. A partially
    // decoded list is never returned, because a partial list would look like a
    // complete one and a missing edge would read as "no dependency".
    //
    // Duplicates collapse to their first occurrence: a dependency is a set of
    // identities, and the materializer records the same set. Order is preserved
    // as recorded; callers that need determinism sort.
    inline DependencyList ParseDependencyList(std::string const& dependenciesJson)
    {
        DependencyList out;
        if (dependenciesJson.size() > kMaxDependencyListBytes)
        {
            out.readable = false;
            out.problemEn = "The recorded dependency list exceeds its size bound and cannot be read.";
            return out;
        }

        std::size_t i = 0;
        auto skipWs = [&] {
            while (i < dependenciesJson.size() &&
                   (dependenciesJson[i] == ' ' || dependenciesJson[i] == '\t' ||
                    dependenciesJson[i] == '\r' || dependenciesJson[i] == '\n'))
                ++i;
        };
        auto fail = [&](std::string why) {
            out.readable = false;
            out.problemEn = std::move(why);
            out.taskIds.clear();
            return out;
        };

        skipWs();
        if (i >= dependenciesJson.size() || dependenciesJson[i] != '[')
            return fail("The recorded dependency list is not a JSON array.");
        ++i;
        skipWs();
        if (i < dependenciesJson.size() && dependenciesJson[i] == ']')
        {
            ++i;
        }
        else
        {
            while (true)
            {
                skipWs();
                if (i >= dependenciesJson.size() || dependenciesJson[i] != '"')
                    return fail("The recorded dependency list contains a non-string entry.");
                ++i;
                std::string id;
                bool closed = false;
                while (i < dependenciesJson.size())
                {
                    char const c = dependenciesJson[i++];
                    if (c == '"') { closed = true; break; }
                    if (static_cast<unsigned char>(c) < 0x20)
                        return fail("The recorded dependency list contains a raw control character.");
                    if (c == '\\')
                    {
                        if (i >= dependenciesJson.size())
                            return fail("The recorded dependency list ends inside an escape.");
                        char const e = dependenciesJson[i++];
                        switch (e)
                        {
                        case '"': id.push_back('"'); break;
                        case '\\': id.push_back('\\'); break;
                        case '/': id.push_back('/'); break;
                        case 'b': id.push_back('\b'); break;
                        case 'f': id.push_back('\f'); break;
                        case 'n': id.push_back('\n'); break;
                        case 'r': id.push_back('\r'); break;
                        case 't': id.push_back('\t'); break;
                        default:
                            // \u escapes are refused rather than guessed: a task
                            // identity is ASCII, and a half-decoded identity is
                            // worse than a stated unreadable list.
                            return fail("The recorded dependency list uses an unsupported escape sequence.");
                        }
                    }
                    else
                    {
                        id.push_back(c);
                    }
                    if (id.size() > kMaxDependencyIdBytes)
                        return fail("The recorded dependency list contains an over-long task identity.");
                }
                if (!closed)
                    return fail("The recorded dependency list ends inside a string.");
                // A decoded escape can still introduce a control character; it
                // would break the one-row-per-line accessible representation.
                for (unsigned char const ch : id)
                    if (ch < 0x20)
                        return fail("The recorded dependency list contains a task identity with a control character.");
                if (id.empty())
                    return fail("The recorded dependency list contains an empty task identity.");
                if (out.taskIds.size() >= kMaxDependencyEntries)
                    return fail("The recorded dependency list exceeds its entry bound.");
                if (std::find(out.taskIds.begin(), out.taskIds.end(), id) == out.taskIds.end())
                    out.taskIds.push_back(std::move(id));

                skipWs();
                if (i < dependenciesJson.size() && dependenciesJson[i] == ',') { ++i; continue; }
                if (i < dependenciesJson.size() && dependenciesJson[i] == ']') { ++i; break; }
                return fail("The recorded dependency list is malformed.");
            }
        }
        skipWs();
        if (i != dependenciesJson.size())
            return fail("The recorded dependency list has trailing content.");
        return out;
    }

    // ------------------------------------------------------------------
    // 3. Read-only projection for a details surface
    // ------------------------------------------------------------------

    enum class DependencyStatus
    {
        Resolved = 0,
        Unresolved,
        Missing
    };

    inline char const* DependencyStatusName(DependencyStatus status) noexcept
    {
        switch (status)
        {
        case DependencyStatus::Resolved: return "RESOLVED";
        case DependencyStatus::Unresolved: return "UNRESOLVED";
        case DependencyStatus::Missing:
        default: return "MISSING";
        }
    }

    struct DependencyRow
    {
        std::string taskId;
        DependencyStatus status{ DependencyStatus::Missing };
        // Durable state of the dependency task. Empty exactly when the
        // dependency task is MISSING from this project's shown rows.
        std::string observedState;
        std::string detailEn;
    };

    // Default and hard bound for projected task rows. A caller may ask for
    // fewer, never for more: the projection must stay bounded regardless of
    // how large the store grows.
    constexpr std::size_t kMaxTaskProjectionRows = 500;

    struct ProjectionInputs
    {
        std::string projectId;
        std::vector<TaskRecord> tasks;
        std::vector<LeaseRecord> leases;
        std::vector<ValidationVerdictStorageRecord> validationVerdicts;
        std::vector<EvidenceManifestStorageRecord> evidenceManifests;
        std::vector<DeliverySummaryStorageRecord> deliverySummaries;
        // Objective text is owned by the plan revision, not by the durable task
        // row. Supply it when the caller has read the authorized plan; when it
        // is absent the row states that it is not recorded in this view.
        std::map<std::string, std::string> objectiveByTaskId;
        // Requirement identities linked to a task are owned by the Requirement
        // service and are not stored on the task row. Supply them when known.
        std::map<std::string, std::vector<std::string>> requirementIdsByTaskId;
        // Attempt and lease details are shown only when the caller has
        // established that this view is authorized to show them. Without it no
        // lease identity, state, attempt or fencing value appears anywhere, and
        // eligibility is computed without lease state and says so.
        bool leaseDetailsAuthorized{ false };
        std::size_t maxRows{ kMaxTaskProjectionRows };
    };

    struct TaskProjectionRow
    {
        std::string taskId;
        std::string objectiveEn;
        bool objectiveRecorded{ false };
        std::string observedStateEn;
        std::string assignedCliEn;
        std::vector<DependencyRow> dependencies;
        std::size_t resolvedDependencyCount{ 0 };
        std::size_t unresolvedDependencyCount{ 0 };
        std::size_t missingDependencyCount{ 0 };
        std::vector<std::string> blockersEn;
        // Advisory only: READY, every recorded dependency RESOLVED, no stated
        // blocker, and (when authorized) no active or unreconciled lease. The
        // Task/DAG Engine and Policy Engine decide actual admission.
        bool eligible{ false };
        // False when lease details were hidden, so `eligible` did not consider
        // them. Never read `eligible` as a lease-admission claim when this is false.
        bool eligibilityComplete{ false };
        std::string eligibilityNoteEn;
        std::string attemptStateEn;
        std::string leaseStateEn;
        std::vector<std::string> linkedRequirementIds;
        std::vector<std::string> linkedValidationIds;
        std::vector<std::string> linkedEvidenceIds;
        std::vector<std::string> linkedDeliveryIds;
        std::string linkedIdentitiesAbsenceEn;
        std::vector<std::string> notesEn;
    };

    struct ProjectionResult
    {
        std::string projectId;
        std::vector<TaskProjectionRow> rows;
        std::vector<std::string> notesEn;
        bool truncated{ false };
        std::size_t totalTaskRows{ 0 };
    };

    struct GraphEdge
    {
        std::string fromTaskId; // the dependent task
        std::string toTaskId;   // the task it depends on
        DependencyStatus status{ DependencyStatus::Missing };
    };

    inline bool IsKnownTaskState(std::string_view state) noexcept
    {
        for (char const* known : { "PROPOSED", "AUTHORIZED", "WAITING_DEPENDENCY", "READY", "RUNNING",
                                   "VERIFYING", "COMPLETED", "FAILED", "BLOCKED", "CANCELLED", "INVALIDATED" })
        {
            if (state == known) return true;
        }
        return false;
    }

    inline ProjectionResult ProjectTaskDependencies(ProjectionInputs const& inputs)
    {
        ProjectionResult result;
        result.projectId = inputs.projectId;
        if (inputs.projectId.empty())
        {
            result.notesEn.push_back("No project identity was supplied; no task rows can be shown.");
            return result;
        }

        std::size_t const bound =
            std::min<std::size_t>(inputs.maxRows == 0 ? kMaxTaskProjectionRows : inputs.maxRows, kMaxTaskProjectionRows);

        // ---- Task rows: project scope, duplicate resolution, bound ----------
        std::vector<TaskRecord> projectTasks;
        std::size_t foreignTasks = 0;
        for (auto const& t : inputs.tasks)
        {
            if (t.projectId == inputs.projectId) projectTasks.push_back(t);
            else ++foreignTasks;
        }

        // Deterministic duplicate resolution: the highest recordVersion is the
        // current row; ties fall back to the newest update, then identity, so
        // input order never decides what the view shows.
        std::sort(projectTasks.begin(), projectTasks.end(),
            [](TaskRecord const& a, TaskRecord const& b)
            {
                if (a.taskId != b.taskId) return a.taskId < b.taskId;
                if (a.recordVersion != b.recordVersion) return a.recordVersion > b.recordVersion;
                if (a.updatedAtUtc != b.updatedAtUtc) return a.updatedAtUtc > b.updatedAtUtc;
                if (a.createdAtUtc != b.createdAtUtc) return a.createdAtUtc > b.createdAtUtc;
                if (a.state != b.state) return a.state < b.state;
                // Total order over everything the projection reads, so even a
                // pathological duplicate cannot make the view depend on the
                // order rows arrived in.
                if (a.taskContractDigest != b.taskContractDigest) return a.taskContractDigest < b.taskContractDigest;
                if (a.dependenciesJson != b.dependenciesJson) return a.dependenciesJson < b.dependenciesJson;
                return a.lastErrorEn < b.lastErrorEn;
            });

        std::vector<TaskRecord> shownTasks;
        std::size_t duplicateTasks = 0;
        for (auto& t : projectTasks)
        {
            if (!shownTasks.empty() && shownTasks.back().taskId == t.taskId)
            {
                ++duplicateTasks;
                continue;
            }
            shownTasks.push_back(t);
        }

        result.totalTaskRows = shownTasks.size();
        if (shownTasks.size() > bound)
        {
            shownTasks.resize(bound);
            result.truncated = true;
            result.notesEn.push_back(
                "Only the first " + std::to_string(bound) + " of " + std::to_string(result.totalTaskRows) +
                " task rows are shown; this view is incomplete.");
        }
        if (foreignTasks > 0)
            result.notesEn.push_back(std::to_string(foreignTasks) +
                " task row(s) belonged to another project and were not shown.");
        if (duplicateTasks > 0)
            result.notesEn.push_back(std::to_string(duplicateTasks) +
                " duplicate task row(s) were superseded by the highest record version.");

        std::map<std::string, TaskRecord const*> taskById;
        for (auto const& t : shownTasks) taskById.emplace(t.taskId, &t);

        // ---- Lease rows ------------------------------------------------------
        std::vector<LeaseRecord> projectLeases;
        std::size_t foreignLeases = 0;
        for (auto const& l : inputs.leases)
        {
            if (l.projectId == inputs.projectId) projectLeases.push_back(l);
            else ++foreignLeases;
        }
        std::sort(projectLeases.begin(), projectLeases.end(),
            [](LeaseRecord const& a, LeaseRecord const& b)
            {
                if (a.leaseId != b.leaseId) return a.leaseId < b.leaseId;
                if (a.recordVersion != b.recordVersion) return a.recordVersion > b.recordVersion;
                if (a.fencingVersion != b.fencingVersion) return a.fencingVersion > b.fencingVersion;
                if (a.state != b.state) return a.state < b.state;
                return a.updatedAtUtc > b.updatedAtUtc;
            });
        if (foreignLeases > 0)
            result.notesEn.push_back(std::to_string(foreignLeases) +
                " lease row(s) belonged to another project and were not shown.");

        std::map<std::string, std::vector<LeaseRecord const*>> leasesByTask;
        for (auto const& l : projectLeases)
        {
            if (taskById.find(l.taskId) == taskById.end())
            {
                result.notesEn.push_back(result.truncated
                    ? "Lease " + l.leaseId + " was not attached: its task is outside the bounded task view."
                    : "Lease " + l.leaseId + " was not attached: task " + l.taskId +
                        " is not present in this project's task rows.");
                continue;
            }
            leasesByTask[l.taskId].push_back(&l);
        }

        // ---- Validation, evidence and delivery rows -------------------------
        std::map<std::string, std::vector<ValidationVerdictStorageRecord const*>> validationsByTask;
        {
            std::size_t foreign = 0;
            for (auto const& v : inputs.validationVerdicts)
            {
                if (v.projectId != inputs.projectId) { ++foreign; continue; }
                validationsByTask[v.taskId].push_back(&v);
            }
            for (auto& [taskId, rows] : validationsByTask)
            {
                (void)taskId;
                std::sort(rows.begin(), rows.end(),
                    [](auto const* a, auto const* b)
                    {
                        if (a->createdAtUtc != b->createdAtUtc) return a->createdAtUtc < b->createdAtUtc;
                        return a->matrixId < b->matrixId;
                    });
            }
            if (foreign > 0)
                result.notesEn.push_back(std::to_string(foreign) +
                    " validation verdict row(s) belonged to another project and were not shown.");
        }

        std::map<std::string, std::vector<EvidenceManifestStorageRecord const*>> evidenceByTask;
        {
            std::size_t foreign = 0;
            for (auto const& e : inputs.evidenceManifests)
            {
                if (e.projectId != inputs.projectId) { ++foreign; continue; }
                evidenceByTask[e.taskId].push_back(&e);
            }
            if (foreign > 0)
                result.notesEn.push_back(std::to_string(foreign) +
                    " evidence manifest row(s) belonged to another project and were not shown.");
        }

        std::map<std::string, std::vector<DeliverySummaryStorageRecord const*>> deliveryByTask;
        {
            std::size_t foreign = 0;
            for (auto const& d : inputs.deliverySummaries)
            {
                if (d.projectId != inputs.projectId) { ++foreign; continue; }
                deliveryByTask[d.taskId].push_back(&d);
            }
            if (foreign > 0)
                result.notesEn.push_back(std::to_string(foreign) +
                    " delivery summary row(s) belonged to another project and were not shown.");
        }

        // ---- One projection row per shown task -------------------------------
        for (auto const& task : shownTasks)
        {
            TaskProjectionRow row;
            row.taskId = task.taskId;
            row.observedStateEn = task.state.empty() ? "UNKNOWN" : task.state;
            if (task.state.empty())
                row.notesEn.push_back("The durable task row records no state; it is shown as UNKNOWN, not as ready.");
            else if (!IsKnownTaskState(task.state))
                row.blockersEn.push_back("The recorded task state '" + task.state + "' is not a known task state.");
            row.assignedCliEn = task.assignedCli.empty() ? "unassigned" : task.assignedCli;
            if (task.assignedCli.empty())
                row.notesEn.push_back("No CLI is assigned on the durable task row.");

            auto const objective = inputs.objectiveByTaskId.find(task.taskId);
            if (objective != inputs.objectiveByTaskId.end() && !objective->second.empty())
            {
                row.objectiveEn = objective->second;
                row.objectiveRecorded = true;
            }
            else
            {
                row.objectiveEn =
                    "Objective text is not recorded on the durable task row and no authorized plan text was supplied to this view.";
                row.objectiveRecorded = false;
            }

            // ---- Dependencies -----------------------------------------------
            DependencyList const deps = ParseDependencyList(task.dependenciesJson);
            if (!deps.readable)
                row.blockersEn.push_back("Dependencies cannot be read: " + deps.problemEn);

            for (auto const& depId : deps.taskIds)
            {
                DependencyRow d;
                d.taskId = depId;
                if (depId == task.taskId)
                {
                    d.status = DependencyStatus::Unresolved;
                    d.observedState = row.observedStateEn;
                    d.detailEn = "The task depends on itself, which is not a valid dependency edge.";
                }
                else
                {
                    auto const dep = taskById.find(depId);
                    if (dep == taskById.end())
                    {
                        d.status = DependencyStatus::Missing;
                        d.detailEn = result.truncated
                            ? "No task with this identity is present in the bounded view; it may exist outside it."
                            : "No task with this identity exists in this project.";
                    }
                    else
                    {
                        d.observedState = dep->second->state.empty() ? "UNKNOWN" : dep->second->state;
                        if (d.observedState == "COMPLETED")
                        {
                            d.status = DependencyStatus::Resolved;
                            d.detailEn = "The dependency is COMPLETED.";
                        }
                        else
                        {
                            d.status = DependencyStatus::Unresolved;
                            d.detailEn = "The dependency is " + d.observedState + " and has not completed.";
                        }
                    }
                }
                switch (d.status)
                {
                case DependencyStatus::Resolved: ++row.resolvedDependencyCount; break;
                case DependencyStatus::Unresolved: ++row.unresolvedDependencyCount; break;
                case DependencyStatus::Missing:
                default: ++row.missingDependencyCount; break;
                }
                row.dependencies.push_back(std::move(d));
            }

            if (deps.readable && deps.taskIds.empty())
                row.notesEn.push_back("The durable task row records no dependencies.");
            if (row.unresolvedDependencyCount > 0 || row.missingDependencyCount > 0)
                row.blockersEn.push_back(
                    std::to_string(row.unresolvedDependencyCount + row.missingDependencyCount) +
                    " dependency edge(s) are not resolved (" + std::to_string(row.missingDependencyCount) +
                    " missing from this project's task rows).");

            // ---- State blockers ---------------------------------------------
            if (row.observedStateEn == "BLOCKED")
            {
                std::string b = "The task is BLOCKED.";
                if (!task.lastErrorEn.empty()) b += " " + task.lastErrorEn;
                row.blockersEn.push_back(std::move(b));
            }
            else if (row.observedStateEn == "FAILED")
            {
                std::string b = "The task FAILED.";
                if (!task.lastErrorEn.empty()) b += " " + task.lastErrorEn;
                row.blockersEn.push_back(std::move(b));
            }
            else if (row.observedStateEn == "WAITING_DEPENDENCY")
            {
                row.blockersEn.push_back("The task is waiting on its dependencies.");
            }
            else if (row.observedStateEn == "CANCELLED" || row.observedStateEn == "INVALIDATED")
            {
                row.blockersEn.push_back("The task is " + row.observedStateEn + " and cannot be admitted.");
            }

            // ---- Validation --------------------------------------------------
            auto const validationIt = validationsByTask.find(task.taskId);
            if (validationIt == validationsByTask.end() || validationIt->second.empty())
            {
                row.notesEn.push_back("No validation verdict is recorded for this task.");
            }
            else
            {
                auto const* latest = validationIt->second.back();
                for (auto const* v : validationIt->second)
                    row.linkedValidationIds.push_back(v->matrixId);
                if (!latest->allBlockingPassed)
                    row.blockersEn.push_back("Validation verdict " + latest->matrixId + " (" + latest->state +
                        ") is not passing.");
            }

            // ---- Evidence and delivery --------------------------------------
            auto const evidenceIt = evidenceByTask.find(task.taskId);
            if (evidenceIt != evidenceByTask.end())
                for (auto const* e : evidenceIt->second) row.linkedEvidenceIds.push_back(e->manifestId);
            auto const deliveryIt = deliveryByTask.find(task.taskId);
            if (deliveryIt != deliveryByTask.end())
                for (auto const* d : deliveryIt->second) row.linkedDeliveryIds.push_back(d->summaryId);

            auto const requirementIt = inputs.requirementIdsByTaskId.find(task.taskId);
            if (requirementIt != inputs.requirementIdsByTaskId.end())
                row.linkedRequirementIds = requirementIt->second;
            std::sort(row.linkedRequirementIds.begin(), row.linkedRequirementIds.end());
            row.linkedRequirementIds.erase(
                std::unique(row.linkedRequirementIds.begin(), row.linkedRequirementIds.end()),
                row.linkedRequirementIds.end());
            std::sort(row.linkedValidationIds.begin(), row.linkedValidationIds.end());
            std::sort(row.linkedEvidenceIds.begin(), row.linkedEvidenceIds.end());
            std::sort(row.linkedDeliveryIds.begin(), row.linkedDeliveryIds.end());

            {
                std::string absence;
                auto state = [&](std::vector<std::string> const& ids, char const* what) {
                    if (ids.empty())
                        absence += std::string(absence.empty() ? "" : " ") + "No linked " + what +
                            " identity is recorded in this view.";
                };
                state(row.linkedRequirementIds, "requirement");
                state(row.linkedValidationIds, "validation");
                state(row.linkedEvidenceIds, "evidence");
                state(row.linkedDeliveryIds, "delivery");
                row.linkedIdentitiesAbsenceEn = std::move(absence);
            }

            // ---- Attempt and lease state -------------------------------------
            if (!inputs.leaseDetailsAuthorized)
            {
                row.attemptStateEn =
                    "Attempt details are not shown because lease details were not authorized for this view.";
                row.leaseStateEn =
                    "Lease details are not shown because they were not authorized for this view.";
                row.eligibilityNoteEn =
                    "Eligibility is advisory and incomplete: lease state was not considered because it is not authorized here.";
                row.eligibilityComplete = false;
            }
            else
            {
                if (task.activeAttemptId.empty())
                    row.attemptStateEn = task.attemptSequence == 0
                        ? "No attempt has been recorded for this task."
                        : "Attempt sequence is " + std::to_string(task.attemptSequence) +
                            " but no active attempt identity is recorded.";
                else
                    row.attemptStateEn = "Active attempt " + task.activeAttemptId +
                        " (sequence " + std::to_string(task.attemptSequence) + ").";

                auto const leasesIt = leasesByTask.find(task.taskId);
                if (leasesIt == leasesByTask.end() || leasesIt->second.empty())
                {
                    row.leaseStateEn = task.activeLeaseId.empty()
                        ? "No lease is recorded for this task."
                        : "No lease row is recorded for this task, but the task row names active lease " +
                            task.activeLeaseId + ".";
                }
                else
                {
                    std::ostringstream os;
                    for (auto const* l : leasesIt->second)
                    {
                        os << "Lease " << l->leaseId << ": state " << l->state
                           << ", CLI " << (l->cliKey.empty() ? "unassigned" : l->cliKey)
                           << ", attempt " << (l->attemptId.empty() ? "none recorded" : l->attemptId)
                           << ", fencing " << l->fencingVersion
                           << ", fenced " << (l->fenced ? "yes" : "no")
                           << ", issued at " << l->issuedAtActiveMs
                           << " ms, expires at " << l->expiresAtActiveMs
                           << " ms, maximum expiry " << l->maxExpiresAtActiveMs << " ms.";
                        if (!l->lastErrorEn.empty()) os << " Recorded error: " << l->lastErrorEn;
                        os << " ";
                    }
                    row.leaseStateEn = os.str();
                    if (!row.leaseStateEn.empty() && row.leaseStateEn.back() == ' ')
                        row.leaseStateEn.pop_back();

                    for (auto const* l : leasesIt->second)
                    {
                        if (l->state == "REQUESTED" || l->state == "ACTIVE" ||
                            l->state == "EXPIRING" || l->state == "REVOKING")
                            row.blockersEn.push_back("Lease " + l->leaseId + " is " + l->state +
                                "; a new lease cannot be admitted until it is reconciled.");
                        else if (l->state == "UNKNOWN")
                            row.blockersEn.push_back("Lease " + l->leaseId +
                                " has an UNKNOWN outcome and must be reconciled before admission.");
                    }
                }

                // A lease the task row points at but the read did not return
                // is unknown, not absent: admission cannot be established.
                if (!task.activeLeaseId.empty())
                {
                    bool activeLeaseFound = false;
                    if (leasesIt != leasesByTask.end())
                        for (auto const* l : leasesIt->second)
                            if (l->leaseId == task.activeLeaseId) activeLeaseFound = true;
                    if (!activeLeaseFound)
                        row.blockersEn.push_back("The task row names active lease " + task.activeLeaseId +
                            ", but no lease row with that identity was loaded; its state is unknown, not absent.");
                }
                row.eligibilityComplete = true;
            }

            // Incomplete observation is never positive: when lease state could
            // not be considered the row is not called eligible, because an
            // active lease it could not see would refuse admission anyway.
            row.eligible =
                row.eligibilityComplete &&
                row.observedStateEn == "READY" &&
                deps.readable &&
                row.unresolvedDependencyCount == 0 &&
                row.missingDependencyCount == 0 &&
                row.blockersEn.empty();

            result.rows.push_back(std::move(row));
        }

        return result;
    }

    // ------------------------------------------------------------------
    // 4. Accessible representations
    // ------------------------------------------------------------------

    inline std::string AccessibleRowText(TaskProjectionRow const& row)
    {
        std::ostringstream os;
        os << "Task " << row.taskId << ". Objective: " << row.objectiveEn;
        if (row.objectiveEn.empty() || row.objectiveEn.back() != '.') os << '.';
        os << " State: " << row.observedStateEn
           << ". Assigned CLI: " << row.assignedCliEn
           << ". Dependencies: " << row.dependencies.size() << " recorded, "
           << row.resolvedDependencyCount << " resolved, "
           << row.unresolvedDependencyCount << " unresolved, "
           << row.missingDependencyCount << " missing.";
        for (auto const& d : row.dependencies)
            os << " Dependency " << d.taskId << " is " << DependencyStatusName(d.status) << ": " << d.detailEn;
        if (row.blockersEn.empty())
            os << " Blockers: none stated.";
        else
            for (auto const& b : row.blockersEn) os << " Blocker: " << b;
        os << ' ' << row.attemptStateEn << ' ' << row.leaseStateEn;
        if (!row.linkedIdentitiesAbsenceEn.empty()) os << ' ' << row.linkedIdentitiesAbsenceEn;
        os << (row.eligible
            ? " Eligible: yes, by the stated rows only; the Task/DAG Engine decides admission."
            : " Eligible: no.");
        if (!row.eligibilityNoteEn.empty()) os << ' ' << row.eligibilityNoteEn;
        for (auto const& n : row.notesEn) os << " Note: " << n;
        return os.str();
    }

    // The primary representation: one plain-text line per view note and per task.
    // A details surface may draw a graph beside this list but must offer it.
    inline std::vector<std::string> AccessibleLinearRows(ProjectionResult const& result)
    {
        std::vector<std::string> lines;
        lines.reserve(result.notesEn.size() + result.rows.size() + 1);
        for (auto const& n : result.notesEn) lines.push_back("View note: " + n);
        for (auto const& r : result.rows) lines.push_back(AccessibleRowText(r));
        if (result.rows.empty()) lines.push_back("No task rows are shown for this project.");
        return lines;
    }

    // Optional companion for a visual graph, derived from the same projection so
    // the graph can never describe something the list does not. Deterministic.
    inline std::vector<GraphEdge> GraphEdges(ProjectionResult const& result)
    {
        std::vector<GraphEdge> edges;
        for (auto const& row : result.rows)
            for (auto const& d : row.dependencies)
                edges.push_back(GraphEdge{ row.taskId, d.taskId, d.status });
        std::sort(edges.begin(), edges.end(),
            [](GraphEdge const& a, GraphEdge const& b)
            {
                if (a.fromTaskId != b.fromTaskId) return a.fromTaskId < b.fromTaskId;
                if (a.toTaskId != b.toTaskId) return a.toTaskId < b.toTaskId;
                return static_cast<int>(a.status) < static_cast<int>(b.status);
            });
        return edges;
    }
}
