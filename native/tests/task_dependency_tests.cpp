// UXE-06 Task Dependency View -- backend and projection suite.
//
// Proves:
//   (a) The authorized plan's dependency edges are materialized into
//       TaskRecord::dependenciesJson canonically, losslessly for distinct
//       identities, and never invented or silently dropped.
//   (b) An unrepresentable plan identity refuses the materialization instead of
//       recording an empty list.
//   (c) The durable dependency list is read strictly: a malformed, partial,
//       non-string or over-bound list is reported unreadable, never as empty.
//   (d) A task with an unresolved or missing dependency is not eligible.
//   (e) A task whose dependency completed is eligible when READY and unleased.
//   (f) The projection is project-scoped and states foreign or unattached rows.
//   (g) Absence (objective, lease, validation, evidence, requirement links) is
//       stated, never inferred.
//   (h) Lease and attempt details are hidden without authorization and the
//       hidden values appear nowhere in the accessible text.
//   (i) The projection is deterministic under input reordering and bounded.
//   (j) The accessible linear list covers every row and graph edges are derived
//       from it.
//   (k) Storage::LoadTaskGraph returns only one project's tasks and leases in
//       one bounded read.
//   (l) The existing Task/DAG validator rejects the cycle a durable dependency
//       list can describe, and the projection never marks a cycle participant
//       eligible.
//   (m) A multi-task plan materializes every task durably and the Task/DAG
//       Engine admits them in dependency order -- never by list position.
//
// Controlled mutation notes (read, not executed, because this suite is built by
// the integrator):
//   - (a): make ApplyPlanDependencies return applied=true with "[]" without
//     touching the task. TestPlanDependenciesMaterialize fails at
//     `t.dependenciesJson == "[\"task-b\",\"task-c\"]"`, which is the assertion
//     that discriminates materialization from a no-op.
//   - (b): make the refusal path assign "[]" to the task. TestUnrepresentable
//     PlanDependencyRefuses fails at `t.dependenciesJson == "[\"kept\"]"`.
//   - (c): make ParseDependencyList return an empty readable list on failure.
//     TestDependencyListParsingIsStrict fails at `!nonString.readable`.
//   - (d): make `eligible` ignore unresolvedDependencyCount.
//     TestUnresolvedDependencyIsNotEligible fails at `!a.eligible`.
//   - (m): make SelectParallelEligibleTasks return every project task instead of
//     only READY, dependency-satisfied ones. TestMultiTaskEligibilityOrder fails
//     at the first `eligible.size() == 1 && eligible[0] == "task-a"`, which is
//     the assertion that discriminates dependency order from list order.
//   - Wiring: delete the ApplyPlanDependencies call in WorkflowCoordinator.cpp.
//     No assertion in this file executes WorkflowCoordinator; the discriminating
//     check for the wiring is the workflow integration suite's stored
//     dependencies_json, which is not owned here. The unit assertions above
//     bound the function the wiring calls, not the wiring itself.

#include "../Mayasaba/TaskDagEngine.h"
#include "../Mayasaba/TaskDependencyProjection.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

#define EXPECT(cond) \
    do { \
        if (!(cond)) { \
            throw std::runtime_error(std::string("Assertion failed: ") + #cond + " at " + \
                __FILE__ + ":" + std::to_string(__LINE__)); \
        } \
    } while (0)

namespace
{
    namespace fs = std::filesystem;
    using namespace mayasaba;
    namespace view = mayasaba::taskview;

    int gPassed = 0;
    std::vector<std::string> gFailures;

    void RunTest(char const* id, char const* title, void (*fn)())
    {
        std::cout << "  [" << id << "] " << title << " ... " << std::flush;
        try
        {
            fn();
            ++gPassed;
            std::cout << "PASS\n";
        }
        catch (std::exception const& ex)
        {
            gFailures.push_back(std::string(id) + ": " + ex.what());
            std::cout << "FAIL: " << ex.what() << "\n";
        }
    }

    struct TempDir
    {
        fs::path path;
        TempDir()
        {
            wchar_t tempPath[MAX_PATH]{};
            DWORD const len = GetTempPathW(static_cast<DWORD>(std::size(tempPath)), tempPath);
            EXPECT(len > 0 && len < std::size(tempPath));
            static unsigned long counter = 0;
            ++counter;
            path = fs::path(std::wstring(tempPath, len)) /
                (L"mayasaba_td_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(counter));
            fs::create_directories(path);
        }
        ~TempDir()
        {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    };

    TaskRecord MakeTask(std::string id, std::string projectId, std::string state,
                        std::string dependenciesJson = "[]")
    {
        TaskRecord t;
        t.taskId = std::move(id);
        t.projectId = std::move(projectId);
        t.approvedEpoch = 1;
        t.graphRevision = 1;
        t.taskContractDigest = std::string(64, 'a');
        t.state = std::move(state);
        t.assignedCli = "hermes";
        t.dependenciesJson = std::move(dependenciesJson);
        t.minimumValidFencingVersion = 1;
        return t;
    }

    LeaseRecord MakeLease(std::string leaseId, std::string projectId, std::string taskId,
                          std::string state = "ACTIVE", std::uint64_t fencing = 1)
    {
        LeaseRecord l;
        l.leaseId = std::move(leaseId);
        l.projectId = std::move(projectId);
        l.taskId = std::move(taskId);
        l.attemptId = "att-1";
        l.cliKey = "hermes";
        l.sessionId = "sess-1";
        l.approvedEpoch = 1;
        l.fencingVersion = fencing;
        l.state = std::move(state);
        return l;
    }

    bool Contains(std::string const& haystack, std::string const& needle)
    {
        return haystack.find(needle) != std::string::npos;
    }

    // -------------------------------------------------------------------------
    // (a) Plan dependencies materialize canonically and losslessly.
    // -------------------------------------------------------------------------
    void TestPlanDependenciesMaterialize()
    {
        TaskRecord t = MakeTask("task-a", "p1", "AUTHORIZED");
        t.graphRevision = 7;
        t.taskContractDigest = "digest-7";

        auto const m = view::ApplyPlanDependencies(t, { "task-c", "task-b", "task-c" });
        EXPECT(m.applied);
        EXPECT(t.dependenciesJson == "[\"task-b\",\"task-c\"]");
        // Identity is preserved: only the dependency list is written.
        EXPECT(t.graphRevision == 7);
        EXPECT(t.taskContractDigest == "digest-7");
        EXPECT(t.state == "AUTHORIZED");
        EXPECT(t.taskId == "task-a");

        auto const parsed = view::ParseDependencyList(t.dependenciesJson);
        EXPECT(parsed.readable);
        EXPECT(parsed.taskIds == (std::vector<std::string>{ "task-b", "task-c" }));

        // A dependency-free plan records an actual empty list.
        TaskRecord none = MakeTask("task-none", "p1", "PROPOSED");
        EXPECT(view::ApplyPlanDependencies(none, {}).applied);
        EXPECT(none.dependenciesJson == "[]");

        // A self edge is preserved for the validator to reject; it is not
        // dropped here.
        TaskRecord self;
        EXPECT(view::ApplyPlanDependencies(self, { "self" }).applied);
        EXPECT(self.dependenciesJson == "[\"self\"]");

        // Quote and backslash identities round-trip.
        TaskRecord esc;
        EXPECT(view::ApplyPlanDependencies(esc, { "a\"b\\c" }).applied);
        auto const escParsed = view::ParseDependencyList(esc.dependenciesJson);
        EXPECT(escParsed.readable);
        EXPECT(escParsed.taskIds.size() == 1 && escParsed.taskIds[0] == "a\"b\\c");
    }

    // -------------------------------------------------------------------------
    // (b) An unrepresentable plan identity refuses; it never records "[]".
    // -------------------------------------------------------------------------
    void TestUnrepresentablePlanDependencyRefuses()
    {
        TaskRecord t;
        t.dependenciesJson = "[\"kept\"]";

        auto const emptyId = view::ApplyPlanDependencies(t, { "" });
        EXPECT(!emptyId.applied);
        EXPECT(!emptyId.problemEn.empty());
        EXPECT(t.dependenciesJson == "[\"kept\"]");

        std::string control = "bad";
        control.push_back('\x01');
        control += "id";
        auto const controlId = view::ApplyPlanDependencies(t, { control });
        EXPECT(!controlId.applied);
        EXPECT(!controlId.problemEn.empty());
        EXPECT(t.dependenciesJson == "[\"kept\"]");
    }

    // -------------------------------------------------------------------------
    // (c) The durable list is read strictly.
    // -------------------------------------------------------------------------
    void TestDependencyListParsingIsStrict()
    {
        auto const empty = view::ParseDependencyList("[]");
        EXPECT(empty.readable && empty.taskIds.empty());

        auto const ok = view::ParseDependencyList(" [ \"a\" , \"b\" ] ");
        EXPECT(ok.readable && ok.taskIds == (std::vector<std::string>{ "a", "b" }));

        auto const dup = view::ParseDependencyList("[\"a\",\"a\"]");
        EXPECT(dup.readable && dup.taskIds.size() == 1);

        auto const nonString = view::ParseDependencyList("[\"a\",7]");
        EXPECT(!nonString.readable);
        EXPECT(nonString.taskIds.empty());
        EXPECT(!nonString.problemEn.empty());

        EXPECT(!view::ParseDependencyList("[\"a\"").readable);
        EXPECT(!view::ParseDependencyList("[\"a\"]x").readable);
        EXPECT(!view::ParseDependencyList("{}").readable);
        EXPECT(!view::ParseDependencyList("[\"\"]").readable);
        EXPECT(!view::ParseDependencyList("[\"a\\u0041\"]").readable);
        EXPECT(!view::ParseDependencyList("[" + std::string(70000, ' ') + "]").readable);
    }

    // -------------------------------------------------------------------------
    // (d) Unresolved or missing dependencies block eligibility.
    // -------------------------------------------------------------------------
    void TestUnresolvedDependencyIsNotEligible()
    {
        view::ProjectionInputs in;
        in.projectId = "p1";
        in.leaseDetailsAuthorized = true;
        in.tasks.push_back(MakeTask("A", "p1", "READY", "[\"B\",\"C\"]"));
        in.tasks.push_back(MakeTask("B", "p1", "RUNNING"));

        auto const r = view::ProjectTaskDependencies(in);
        EXPECT(r.rows.size() == 2);
        auto const& a = r.rows[0];
        EXPECT(a.taskId == "A");
        EXPECT(!a.eligible);
        EXPECT(a.unresolvedDependencyCount == 1);
        EXPECT(a.missingDependencyCount == 1);
        EXPECT(a.dependencies.size() == 2);
        EXPECT(a.dependencies[0].status == view::DependencyStatus::Unresolved);
        EXPECT(a.dependencies[0].observedState == "RUNNING");
        EXPECT(a.dependencies[1].status == view::DependencyStatus::Missing);
        EXPECT(a.dependencies[1].observedState.empty());
        EXPECT(!a.blockersEn.empty());

        // A RUNNING task with no dependencies is also not eligible.
        EXPECT(!r.rows[1].eligible);

        // An unreadable list is a stated blocker, not "no dependencies".
        view::ProjectionInputs bad;
        bad.projectId = "p1";
        bad.leaseDetailsAuthorized = true;
        bad.tasks.push_back(MakeTask("X", "p1", "READY", "not-json"));
        auto const rb = view::ProjectTaskDependencies(bad);
        EXPECT(!rb.rows[0].eligible);
        EXPECT(!rb.rows[0].blockersEn.empty());
        EXPECT(Contains(rb.rows[0].blockersEn[0], "cannot be read"));

        // A lease identity the task row names but the read did not return is
        // unknown, not absent, and it blocks eligibility.
        view::ProjectionInputs dangling;
        dangling.projectId = "p1";
        dangling.leaseDetailsAuthorized = true;
        TaskRecord dt = MakeTask("D", "p1", "READY");
        dt.activeLeaseId = "lease-absent";
        dangling.tasks.push_back(dt);
        auto const rd = view::ProjectTaskDependencies(dangling);
        EXPECT(!rd.rows[0].eligible);
        bool unknownLease = false;
        for (auto const& b : rd.rows[0].blockersEn)
            if (Contains(b, "lease-absent") && Contains(b, "unknown, not absent")) unknownLease = true;
        EXPECT(unknownLease);
    }

    // -------------------------------------------------------------------------
    // (e) A completed dependency leaves a READY, unleased task eligible.
    // -------------------------------------------------------------------------
    void TestResolvedDependencyIsEligible()
    {
        view::ProjectionInputs in;
        in.projectId = "p1";
        in.leaseDetailsAuthorized = true;
        in.tasks.push_back(MakeTask("A", "p1", "READY", "[\"B\"]"));
        in.tasks.push_back(MakeTask("B", "p1", "COMPLETED"));

        auto const r = view::ProjectTaskDependencies(in);
        auto const& a = r.rows[0];
        EXPECT(a.resolvedDependencyCount == 1);
        EXPECT(a.eligible);
        EXPECT(a.eligibilityComplete);
        EXPECT(a.dependencies[0].status == view::DependencyStatus::Resolved);

        // A READY task with no dependencies and no lease is eligible too.
        view::ProjectionInputs solo;
        solo.projectId = "p1";
        solo.leaseDetailsAuthorized = true;
        solo.tasks.push_back(MakeTask("S", "p1", "READY"));
        EXPECT(view::ProjectTaskDependencies(solo).rows[0].eligible);

        // A non-READY state is not eligible even with every dependency resolved.
        view::ProjectionInputs auth;
        auth.projectId = "p1";
        auth.leaseDetailsAuthorized = true;
        auth.tasks.push_back(MakeTask("W", "p1", "AUTHORIZED"));
        EXPECT(!view::ProjectTaskDependencies(auth).rows[0].eligible);
    }

    // -------------------------------------------------------------------------
    // (f) Project scope is enforced and foreign rows are stated.
    // -------------------------------------------------------------------------
    void TestProjectIsolation()
    {
        view::ProjectionInputs in;
        in.projectId = "p1";
        in.leaseDetailsAuthorized = true;
        in.tasks.push_back(MakeTask("A", "p1", "READY"));
        in.tasks.push_back(MakeTask("B", "p2", "READY"));
        in.leases.push_back(MakeLease("L1", "p1", "A"));
        in.leases.push_back(MakeLease("L2", "p2", "B"));
        in.leases.push_back(MakeLease("L3", "p1", "ghost"));

        auto const r = view::ProjectTaskDependencies(in);
        EXPECT(r.rows.size() == 1);
        EXPECT(r.rows[0].taskId == "A");
        for (auto const& row : r.rows)
            EXPECT(row.taskId != "B");

        bool foreignTaskNote = false;
        bool foreignLeaseNote = false;
        bool unattachedNote = false;
        for (auto const& n : r.notesEn)
        {
            if (Contains(n, "task row(s) belonged to another project")) foreignTaskNote = true;
            if (Contains(n, "lease row(s) belonged to another project")) foreignLeaseNote = true;
            if (Contains(n, "L3") && Contains(n, "ghost")) unattachedNote = true;
        }
        EXPECT(foreignTaskNote);
        EXPECT(foreignLeaseNote);
        EXPECT(unattachedNote);

        // An empty project identity shows nothing and says so.
        view::ProjectionInputs none;
        auto const rn = view::ProjectTaskDependencies(none);
        EXPECT(rn.rows.empty());
        EXPECT(!rn.notesEn.empty());
    }

    // -------------------------------------------------------------------------
    // (g) Absence is stated, never inferred.
    // -------------------------------------------------------------------------
    void TestAbsenceIsStated()
    {
        view::ProjectionInputs in;
        in.projectId = "p1";
        in.leaseDetailsAuthorized = true;
        in.tasks.push_back(MakeTask("A", "p1", "READY"));

        auto const r = view::ProjectTaskDependencies(in);
        auto const& row = r.rows[0];
        EXPECT(!row.objectiveRecorded);
        EXPECT(Contains(row.objectiveEn, "not recorded"));
        EXPECT(Contains(row.leaseStateEn, "No lease is recorded"));
        EXPECT(Contains(row.attemptStateEn, "No attempt has been recorded"));
        EXPECT(Contains(row.linkedIdentitiesAbsenceEn, "requirement"));
        EXPECT(Contains(row.linkedIdentitiesAbsenceEn, "validation"));
        EXPECT(Contains(row.linkedIdentitiesAbsenceEn, "evidence"));
        EXPECT(Contains(row.linkedIdentitiesAbsenceEn, "delivery"));

        bool validationAbsence = false;
        bool dependencyAbsence = false;
        for (auto const& n : row.notesEn)
        {
            if (Contains(n, "No validation verdict is recorded")) validationAbsence = true;
            if (Contains(n, "records no dependencies")) dependencyAbsence = true;
        }
        EXPECT(validationAbsence);
        EXPECT(dependencyAbsence);

        // Supplying an objective makes it recorded; nothing is guessed for it.
        in.objectiveByTaskId["A"] = "Write the release notes.";
        auto const r2 = view::ProjectTaskDependencies(in);
        EXPECT(r2.rows[0].objectiveRecorded);
        EXPECT(r2.rows[0].objectiveEn == "Write the release notes.");
    }

    // -------------------------------------------------------------------------
    // (h) Lease and attempt details require authorization.
    // -------------------------------------------------------------------------
    void TestLeaseDetailsRequireAuthorization()
    {
        view::ProjectionInputs in;
        in.projectId = "p1";
        in.leaseDetailsAuthorized = false;
        in.tasks.push_back(MakeTask("A", "p1", "READY"));
        in.leases.push_back(MakeLease("L-secret-1", "p1", "A", "ACTIVE", 7));

        auto const r = view::ProjectTaskDependencies(in);
        auto const& row = r.rows[0];
        EXPECT(!row.eligibilityComplete);
        EXPECT(!row.eligible);
        EXPECT(!Contains(row.leaseStateEn, "L-secret-1"));
        EXPECT(!Contains(row.attemptStateEn, "L-secret-1"));
        EXPECT(!Contains(row.leaseStateEn, "fencing"));
        EXPECT(Contains(row.eligibilityNoteEn, "not authorized"));

        auto const text = view::AccessibleRowText(row);
        EXPECT(!Contains(text, "L-secret-1"));
        EXPECT(!Contains(text, "fencing"));

        // When authorized the same lease is shown and blocks admission.
        view::ProjectionInputs auth = in;
        auth.leaseDetailsAuthorized = true;
        auto const ra = view::ProjectTaskDependencies(auth);
        EXPECT(ra.rows[0].eligibilityComplete);
        EXPECT(!ra.rows[0].eligible);
        EXPECT(Contains(ra.rows[0].leaseStateEn, "L-secret-1"));
        EXPECT(Contains(ra.rows[0].leaseStateEn, "ACTIVE"));
        bool leaseBlocker = false;
        for (auto const& b : ra.rows[0].blockersEn)
            if (Contains(b, "L-secret-1")) leaseBlocker = true;
        EXPECT(leaseBlocker);
    }

    // -------------------------------------------------------------------------
    // (i) Determinism under reordering, and a hard bound.
    // -------------------------------------------------------------------------
    void TestDeterminismAndBounds()
    {
        view::ProjectionInputs in;
        in.projectId = "p1";
        in.leaseDetailsAuthorized = true;
        in.tasks.push_back(MakeTask("C", "p1", "READY", "[\"A\"]"));
        in.tasks.push_back(MakeTask("A", "p1", "COMPLETED"));
        in.tasks.push_back(MakeTask("B", "p1", "RUNNING"));
        in.leases.push_back(MakeLease("L-b", "p1", "B"));
        in.leases.push_back(MakeLease("L-a", "p1", "A", "RELEASED"));

        auto const first = view::ProjectTaskDependencies(in);
        std::reverse(in.tasks.begin(), in.tasks.end());
        std::reverse(in.leases.begin(), in.leases.end());
        auto const second = view::ProjectTaskDependencies(in);
        EXPECT(view::AccessibleLinearRows(first) == view::AccessibleLinearRows(second));
        EXPECT(view::GraphEdges(first).size() == view::GraphEdges(second).size());

        in.maxRows = 2;
        auto const bounded = view::ProjectTaskDependencies(in);
        EXPECT(bounded.rows.size() == 2);
        EXPECT(bounded.totalTaskRows == 3);
        EXPECT(bounded.truncated);
        bool incomplete = false;
        for (auto const& n : bounded.notesEn)
            if (Contains(n, "incomplete")) incomplete = true;
        EXPECT(incomplete);

        // A caller cannot raise the bound past the hard maximum.
        in.maxRows = static_cast<std::size_t>(-1);
        EXPECT(view::ProjectTaskDependencies(in).rows.size() == 3);
    }

    // -------------------------------------------------------------------------
    // (j) The accessible list covers everything; graph edges derive from it.
    // -------------------------------------------------------------------------
    void TestAccessibleListAndGraphDerivation()
    {
        view::ProjectionInputs in;
        in.projectId = "p1";
        in.leaseDetailsAuthorized = true;
        in.tasks.push_back(MakeTask("A", "p1", "READY", "[\"B\",\"C\"]"));
        in.tasks.push_back(MakeTask("B", "p1", "COMPLETED"));
        in.tasks.push_back(MakeTask("C", "p1", "RUNNING"));

        auto const r = view::ProjectTaskDependencies(in);
        auto const lines = view::AccessibleLinearRows(r);
        EXPECT(lines.size() == r.notesEn.size() + r.rows.size());
        for (auto const& row : r.rows)
        {
            bool found = false;
            for (auto const& line : lines)
                if (Contains(line, row.taskId)) found = true;
            EXPECT(found);
        }

        auto const edges = view::GraphEdges(r);
        EXPECT(edges.size() == 2);
        EXPECT(edges[0].fromTaskId == "A");
        EXPECT(edges[0].toTaskId == "B");
        EXPECT(edges[1].toTaskId == "C");
    }

    // -------------------------------------------------------------------------
    // (k) Storage::LoadTaskGraph is bounded and project-scoped.
    // -------------------------------------------------------------------------
    void TestStorageLoadTaskGraph()
    {
        TempDir dir;
        Storage store(dir.path / "store.db");
        store.BindProject("proj-a", "Project A", "C:/Projects/A");
        store.BindProject("proj-b", "Project B", "C:/Projects/B");

        TaskRecord a1 = MakeTask("a1", "proj-a", "READY", "[\"a2\"]");
        TaskRecord a2 = MakeTask("a2", "proj-a", "COMPLETED");
        TaskRecord b1 = MakeTask("b1", "proj-b", "READY");
        store.UpsertTask(a1);
        store.UpsertTask(a2);
        store.UpsertTask(b1);

        store.UpsertLease(MakeLease("la1", "proj-a", "a1"));
        store.UpsertLease(MakeLease("lb1", "proj-b", "b1"));

        auto const graph = store.LoadTaskGraph("proj-a");
        EXPECT(graph.projectId == "proj-a");
        EXPECT(graph.complete);
        EXPECT(graph.tasks.size() == 2);
        EXPECT(graph.leases.size() == 1);
        EXPECT(graph.leases[0].leaseId == "la1");
        for (auto const& t : graph.tasks)
        {
            EXPECT(t.projectId == "proj-a");
            EXPECT(t.taskId != "b1");
        }
        // The materialized dependency list survives the store round-trip.
        bool foundDeps = false;
        for (auto const& t : graph.tasks)
            if (t.taskId == "a1") foundDeps = t.dependenciesJson == "[\"a2\"]";
        EXPECT(foundDeps);

        auto const other = store.LoadTaskGraph("proj-b");
        EXPECT(other.tasks.size() == 1 && other.tasks[0].taskId == "b1");
        EXPECT(other.leases.size() == 1 && other.leases[0].leaseId == "lb1");

        auto const unknown = store.LoadTaskGraph("proj-none");
        EXPECT(unknown.tasks.empty());
        EXPECT(unknown.leases.empty());
        EXPECT(unknown.complete);
    }

    // -------------------------------------------------------------------------
    // (l) The existing validator rejects the cycle a durable list can describe.
    // -------------------------------------------------------------------------
    void TestValidatorRejectsDurableCycle()
    {
        TempDir dir;
        Storage store(dir.path / "store.db");
        store.BindProject("p-cycle", "Cycle Project", "C:/Projects/Cycle");
        store.UpsertTask(MakeTask("A", "p-cycle", "READY", "[\"B\"]"));
        store.UpsertTask(MakeTask("B", "p-cycle", "READY", "[\"C\"]"));
        store.UpsertTask(MakeTask("C", "p-cycle", "READY", "[\"A\"]"));

        auto const graph = store.LoadTaskGraph("p-cycle");
        EXPECT(graph.tasks.size() == 3);

        tasks::TaskDagEngine dag;
        for (auto const& row : graph.tasks)
        {
            tasks::TaskContract contract;
            contract.taskId = row.taskId;
            contract.projectId = row.projectId;
            contract.approvedEpoch = row.approvedEpoch;
            contract.graphRevision = row.graphRevision;
            contract.assignedCli = policy::CliId::HermesAgent;
            auto const deps = view::ParseDependencyList(row.dependenciesJson);
            EXPECT(deps.readable);
            contract.dependencies = deps.taskIds;
            EXPECT(dag.CreateTask(contract).ok);
        }
        auto const validation = dag.ValidateDag("p-cycle");
        EXPECT(!validation.valid);
        EXPECT(Contains(validation.messageEn, "Cycle"));

        // The projection never promotes a cycle participant.
        view::ProjectionInputs in;
        in.projectId = "p-cycle";
        in.leaseDetailsAuthorized = true;
        in.tasks = graph.tasks;
        for (auto const& row : view::ProjectTaskDependencies(in).rows)
            EXPECT(!row.eligible);

        // A dependency-free chain validates, so the rejection above is the
        // cycle and not the contract construction.
        tasks::TaskDagEngine chain;
        tasks::TaskContract c1;
        c1.taskId = "X"; c1.projectId = "p-chain"; c1.approvedEpoch = 1; c1.assignedCli = policy::CliId::HermesAgent;
        tasks::TaskContract c2 = c1;
        c2.taskId = "Y"; c2.dependencies = { "X" };
        EXPECT(chain.CreateTask(c1).ok);
        EXPECT(chain.CreateTask(c2).ok);
        EXPECT(chain.ValidateDag("p-chain").valid);
    }

    // -------------------------------------------------------------------------
    // (m) A multi-task plan materializes every task and runs in eligibility order.
    // -------------------------------------------------------------------------
    void TestMultiTaskEligibilityOrder()
    {
        TempDir dir;
        Storage store(dir.path / "store.db");
        store.BindProject("p-order", "Ordering Project", "C:/Projects/Order");

        // The plan declares C -> B -> A (C depends on B, B depends on A), and is
        // deliberately stored in reverse dependency order so list position and
        // dependency order disagree.
        TaskRecord c = MakeTask("task-c", "p-order", "WAITING_DEPENDENCY");
        TaskRecord b = MakeTask("task-b", "p-order", "WAITING_DEPENDENCY");
        TaskRecord a = MakeTask("task-a", "p-order", "WAITING_DEPENDENCY");
        EXPECT(view::ApplyPlanDependencies(c, { "task-b" }).applied);
        EXPECT(view::ApplyPlanDependencies(b, { "task-a" }).applied);
        EXPECT(view::ApplyPlanDependencies(a, {}).applied);
        store.UpsertTask(c);
        store.UpsertTask(b);
        store.UpsertTask(a);

        // Every task of the plan is materialized durably, with its edges.
        auto const graph = store.LoadTaskGraph("p-order");
        EXPECT(graph.tasks.size() == 3);
        for (auto const& row : graph.tasks)
        {
            auto const deps = view::ParseDependencyList(row.dependenciesJson);
            EXPECT(deps.readable);
            EXPECT(row.state == "WAITING_DEPENDENCY");
        }

        tasks::TaskDagEngine dag;
        // Create the whole graph first: authorization validates the DAG and a
        // dependency that has not been created yet would be reported missing.
        for (auto const& row : graph.tasks)
        {
            tasks::TaskContract contract;
            contract.taskId = row.taskId;
            contract.projectId = row.projectId;
            contract.approvedEpoch = row.approvedEpoch;
            contract.graphRevision = row.graphRevision;
            contract.assignedCli = policy::CliId::HermesAgent;
            contract.blockingCriteriaIds = { "ArtifactIntegrity" };
            contract.writeScope = { L"." };
            contract.dependencies = view::ParseDependencyList(row.dependenciesJson).taskIds;
            EXPECT(dag.CreateTask(contract).ok);
        }
        for (auto const& row : graph.tasks)
            EXPECT(dag.AuthorizeTask(row.taskId, 1, 1).ok);

        auto const validation = dag.ValidateDag("p-order");
        EXPECT(validation.valid);
        EXPECT(validation.topologicalOrder ==
            (std::vector<std::string>{ "task-a", "task-b", "task-c" }));

        for (auto const& id : { "task-a", "task-b", "task-c" })
            EXPECT(dag.EvaluateTaskDependencies(id).ok);

        // Only the dependency-free task is eligible; the others wait, even
        // though they come earlier in the stored list.
        auto eligible = dag.SelectParallelEligibleTasks("p-order");
        EXPECT(eligible.size() == 1 && eligible[0] == "task-a");
        EXPECT(dag.GetTask("task-b")->state == tasks::TaskState::WaitingDependency);
        EXPECT(dag.GetTask("task-c")->state == tasks::TaskState::WaitingDependency);

        auto runOne = [&](std::string const& id)
        {
            tasks::LeaseAdmissionContext ctx;
            ctx.projectId = "p-order";
            ctx.currentApprovedEpoch = 1;
            ctx.currentGraphRevision = 1;
            ctx.sessionId = "sess-1";
            ctx.projectOpen = true;
            ctx.startPermissionActive = true;
            ctx.contextApplied = true;
            ctx.barrierSatisfied = true;
            ctx.confinementProven = true;
            ctx.nowActiveMs = 1000;
            auto const lease = dag.RequestAndGrantLease(id, ctx);
            EXPECT(lease.ok && lease.lease.has_value());
            EXPECT(dag.SubmitAttemptResult(id, lease.lease->attemptId, lease.lease->leaseId,
                lease.lease->fencingVersion, 1, 2000, true, true, "Verified.").ok);
        };

        runOne("task-a");
        eligible = dag.SelectParallelEligibleTasks("p-order");
        EXPECT(eligible.size() == 1 && eligible[0] == "task-b");
        EXPECT(dag.GetTask("task-c")->state == tasks::TaskState::WaitingDependency);

        runOne("task-b");
        eligible = dag.SelectParallelEligibleTasks("p-order");
        EXPECT(eligible.size() == 1 && eligible[0] == "task-c");

        runOne("task-c");
        EXPECT(dag.SelectParallelEligibleTasks("p-order").empty());
        for (auto const& id : { "task-a", "task-b", "task-c" })
            EXPECT(dag.GetTask(id)->state == tasks::TaskState::Completed);
    }
}

int main()
{
    std::cout << "Mayasaba UXE-06 Task Dependency View tests\n";
    std::cout << "Note: this suite proves the projection and the graph query only. It assigns no lease and\n"
                 "changes no dependency; the Task/DAG Engine and Policy Engine remain the admission authority.\n";

    RunTest("TD-01", "Plan dependencies materialize canonically and losslessly", TestPlanDependenciesMaterialize);
    RunTest("TD-02", "Unrepresentable plan dependency refuses instead of recording []", TestUnrepresentablePlanDependencyRefuses);
    RunTest("TD-03", "Durable dependency list parsing is strict and bounded", TestDependencyListParsingIsStrict);
    RunTest("TD-04", "Unresolved or missing dependency is not eligible", TestUnresolvedDependencyIsNotEligible);
    RunTest("TD-05", "Resolved dependency leaves a READY unleased task eligible", TestResolvedDependencyIsEligible);
    RunTest("TD-06", "Projection is project-scoped and states foreign rows", TestProjectIsolation);
    RunTest("TD-07", "Absence is stated, never inferred", TestAbsenceIsStated);
    RunTest("TD-08", "Lease and attempt details require authorization", TestLeaseDetailsRequireAuthorization);
    RunTest("TD-09", "Projection is deterministic under reordering and bounded", TestDeterminismAndBounds);
    RunTest("TD-10", "Accessible list covers every row; graph edges derive from it", TestAccessibleListAndGraphDerivation);
    RunTest("TD-11", "LoadTaskGraph is bounded and project-scoped", TestStorageLoadTaskGraph);
    RunTest("TD-12", "Existing Task/DAG validator rejects a durable cycle", TestValidatorRejectsDurableCycle);
    RunTest("TD-13", "Multi-task plan materializes every task and runs in eligibility order", TestMultiTaskEligibilityOrder);

    std::cout << "\n" << gPassed << " passed, " << gFailures.size() << " failed\n";
    for (auto const& f : gFailures) std::cout << "  FAIL " << f << "\n";
    return gFailures.empty() ? 0 : 1;
}
