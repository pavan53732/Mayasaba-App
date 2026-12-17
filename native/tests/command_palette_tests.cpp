// Tests for the UXE-11 command catalog (CommandPalette.h).
//
// The catalog is pure, so every availability rule is asserted without a
// window. The invariants that matter are that a disabled command always says
// why, that the catalog never offers an action the documented state forbids,
// and that filtering is deterministic and bounded.

#include "../Mayasaba/CommandPalette.h"

#include <algorithm>
#include <iostream>
#include <set>
#include <string>

namespace
{
    int g_checks = 0;
    int g_failures = 0;

    void Expect(bool condition, std::string const& what)
    {
        ++g_checks;
        if (!condition)
        {
            ++g_failures;
            std::cout << "FAIL: " << what << "\n";
        }
    }

    using mayasaba::ui::CommandEntry;
    using mayasaba::ui::CommandId;
    using mayasaba::ui::CommandPaletteState;

    CommandEntry const* Find(std::vector<CommandEntry> const& catalog, CommandId id)
    {
        auto const it = std::find_if(catalog.begin(), catalog.end(),
                                    [id](CommandEntry const& e) { return e.id == id; });
        return it == catalog.end() ? nullptr : &*it;
    }

    CommandPaletteState BoundOpen()
    {
        CommandPaletteState state;
        state.projectBound = true;
        return state;
    }
}

int main()
{
    using namespace mayasaba::ui;

    // 1. No project: only the commands that need no project are enabled.
    {
        auto const catalog = BuildCommandCatalog(CommandPaletteState{});
        Expect(Find(catalog, CommandId::SwitchProject)->enabled, "Switch project is available without a project");
        Expect(Find(catalog, CommandId::ExitApplication)->enabled, "Exit is available without a project");
        Expect(!Find(catalog, CommandId::SendMessage)->enabled, "Send is refused without a project");
        Expect(!Find(catalog, CommandId::StartSessions)->enabled, "Start is refused without a project");
        Expect(!Find(catalog, CommandId::ReopenProject)->enabled, "Reopen is refused without a project");
    }

    // 2. Bound open project: send and start are offered; session controls wait.
    {
        auto const catalog = BuildCommandCatalog(BoundOpen());
        Expect(Find(catalog, CommandId::SendMessage)->enabled, "Send is offered in a bound project");
        Expect(Find(catalog, CommandId::StartSessions)->enabled, "Start is offered before sessions run");
        Expect(!Find(catalog, CommandId::PauseSessions)->enabled, "Pause is refused before Start");
        Expect(!Find(catalog, CommandId::ResumeSessions)->enabled, "Resume is refused before Start");
        Expect(!Find(catalog, CommandId::StopSessions)->enabled, "Stop is refused before Start");
        Expect(!Find(catalog, CommandId::ReopenProject)->enabled, "Reopen is refused for an open project");
    }

    // 3. Running, unpaused sessions expose Pause and Stop, not Start or Resume.
    {
        auto state = BoundOpen();
        state.sessionsStarted = true;
        auto const catalog = BuildCommandCatalog(state);
        Expect(!Find(catalog, CommandId::StartSessions)->enabled, "Start is refused once sessions are started");
        Expect(Find(catalog, CommandId::PauseSessions)->enabled, "Pause is offered while running");
        Expect(!Find(catalog, CommandId::ResumeSessions)->enabled, "Resume is refused while running");
        Expect(Find(catalog, CommandId::StopSessions)->enabled, "Stop is offered while running");
    }

    // 4. Paused sessions expose Resume instead of Pause.
    {
        auto state = BoundOpen();
        state.sessionsStarted = true;
        state.sessionsPaused = true;
        auto const catalog = BuildCommandCatalog(state);
        Expect(!Find(catalog, CommandId::PauseSessions)->enabled, "Pause is refused while paused");
        Expect(Find(catalog, CommandId::ResumeSessions)->enabled, "Resume is offered while paused");
        Expect(Find(catalog, CommandId::StopSessions)->enabled, "Stop is offered while paused");
    }

    // 5. A pending submission replaces Send with Reconcile.
    {
        auto state = BoundOpen();
        state.pendingSubmission = true;
        auto const catalog = BuildCommandCatalog(state);
        Expect(Find(catalog, CommandId::SendMessage) == nullptr, "Send is not listed while a submission is pending");
        Expect(Find(catalog, CommandId::ReconcileSend) != nullptr
                   && Find(catalog, CommandId::ReconcileSend)->enabled,
               "Reconcile is offered while a submission is pending");
    }

    // 6. Closed project: Send refused with the reopen reason, Reopen offered.
    {
        auto state = BoundOpen();
        state.projectClosed = true;
        auto const catalog = BuildCommandCatalog(state);
        auto const* send = Find(catalog, CommandId::SendMessage);
        Expect(send && !send->enabled && send->unavailableReasonEn.find("Reopen") != std::string::npos,
               "Send in a closed project names Reopen as the recovery");
        Expect(Find(catalog, CommandId::ReopenProject)->enabled, "Reopen is offered for a closed project");
    }

    // 7. Busy refuses the actions that would race the current operation.
    {
        auto state = BoundOpen();
        state.busy = true;
        auto const catalog = BuildCommandCatalog(state);
        Expect(!Find(catalog, CommandId::SendMessage)->enabled, "Send is refused while busy");
        Expect(!Find(catalog, CommandId::StartSessions)->enabled, "Start is refused while busy");
    }

    // 8. An open search overlay cannot be opened again.
    {
        auto state = BoundOpen();
        state.searchOpen = true;
        auto const catalog = BuildCommandCatalog(state);
        Expect(!Find(catalog, CommandId::OpenSearch)->enabled, "Search is refused while its overlay is open");
    }

    // 9. Invariant: every entry is enabled XOR carries a reason, and ids are unique
    //    within each catalog. The set is fresh per catalog and the insert result is
    //    the assertion, so a command id emitted twice fails.
    {
        for (auto const& state : { CommandPaletteState{}, BoundOpen() })
        {
            std::set<CommandId> ids;
            for (auto const& entry : BuildCommandCatalog(state))
            {
                Expect(ids.insert(entry.id).second,
                       "each command id appears exactly once in one catalog: " + entry.labelEn);
                Expect(entry.enabled != !entry.unavailableReasonEn.empty(),
                       "every command is enabled exactly when it has no reason: " + entry.labelEn);
                Expect(!entry.labelEn.empty(), "every command has an English label");
            }
        }
    }

    // 10. Determinism: the same state always yields the same catalog.
    {
        auto const a = BuildCommandCatalog(BoundOpen());
        auto const b = BuildCommandCatalog(BoundOpen());
        Expect(a.size() == b.size(), "the catalog size is stable");
        for (std::size_t i = 0; i < a.size() && i < b.size(); ++i)
            Expect(a[i].id == b[i].id && a[i].enabled == b[i].enabled, "the catalog order and state are stable");
    }

    // 11. Filtering: empty query bounded, case-insensitive subsequence, order kept.
    {
        auto const catalog = BuildCommandCatalog(BoundOpen());
        Expect(FilterCommands(catalog, "").size() == catalog.size(), "an empty query lists the whole catalog");
        Expect(FilterCommands(catalog, "", 3).size() == 3, "the result limit is honored");

        auto const matches = FilterCommands(catalog, "STSET");
        bool const startMatched = std::any_of(matches.begin(), matches.end(),
            [](CommandEntry const& e) { return e.id == CommandId::StartSessions; });
        Expect(startMatched, "an uppercase subsequence matches Start case-insensitively");

        auto const ordered = FilterCommands(catalog, "s");
        Expect(ordered.size() >= 2, "the order check has at least two filtered entries to compare");
        // Order is catalog order, not label order: each filtered entry's index in
        // the catalog must be strictly greater than the previous entry's. A swap
        // of any two entries (adjacent or not) breaks strict increase.
        bool preservesOrder = true;
        std::size_t previousIndex = 0;
        for (std::size_t i = 0; i < ordered.size(); ++i)
        {
            std::size_t catalogIndex = 0;
            while (catalogIndex < catalog.size() && catalog[catalogIndex].id != ordered[i].id) ++catalogIndex;
            if (catalogIndex == catalog.size()) { preservesOrder = false; break; }
            if (i > 0 && catalogIndex <= previousIndex) preservesOrder = false;
            previousIndex = catalogIndex;
        }
        Expect(preservesOrder, "filtering preserves catalog order (catalog indices strictly increase)");

        Expect(FilterCommands(catalog, "zzzz-no-such-command").empty(), "an unmatched query yields no entries");
    }

    std::cout << "\n" << (g_failures == 0 ? "PASS" : "FAIL") << ": " << g_checks
              << " command-palette checks executed, " << g_failures << " failed\n";
    return g_failures == 0 ? 0 : 1;
}
