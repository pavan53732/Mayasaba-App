#pragma once
// UXE-11 Command Palette: a pure catalog of the native application commands.
//
// A palette entry is not a new authority. Invoking one calls the exact same
// handler as its visible button or menu item; the palette only decides which
// entries are listed and whether each is currently permitted. Keeping the
// catalog pure (no WinUI, no store, no process) makes the availability rules
// testable without a window.
//
// The state passed in is a projection of the live controls, not a second
// policy source: MainWindow fills it from the controls' own IsEnabled and
// Visibility state, so the palette can never offer a command that its button
// would refuse.

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <string>
#include <vector>

namespace mayasaba::ui
{
    // What the catalog needs to know, observed from the existing UI state.
    struct CommandPaletteState
    {
        bool projectBound{false};
        bool projectClosed{false};
        bool busy{false};
        bool pendingSubmission{false};
        bool searchOpen{false};
        bool sessionsStarted{false};
        bool sessionsPaused{false};
        bool actionCenterDetailsOpen{false};
    };

    enum class CommandId
    {
        FocusComposer,
        OpenSearch,
        SendMessage,
        ReconcileSend,
        StartSessions,
        PauseSessions,
        ResumeSessions,
        StopSessions,
        ReopenProject,
        ShowActionCenterDetails,
        SwitchProject,
        ExitApplication,
    };

    struct CommandEntry
    {
        CommandId id{CommandId::FocusComposer};
        std::string labelEn;
        std::string descriptionEn;
        // The documented keyboard gesture, when the command has one. A palette
        // entry never invents a shortcut the application does not handle.
        std::string gesture;
        bool enabled{false};
        // Why the command is unavailable. Empty exactly when enabled.
        std::string unavailableReasonEn;
    };

    namespace detail
    {
        inline CommandEntry Make(CommandId id, char const* label, char const* description,
                                 char const* gesture, bool enabled, char const* reason = "")
        {
            CommandEntry entry;
            entry.id = id;
            entry.labelEn = label;
            entry.descriptionEn = description;
            entry.gesture = gesture;
            entry.enabled = enabled;
            entry.unavailableReasonEn = enabled ? std::string{} : std::string{ reason };
            return entry;
        }
    }

    // Every registered command in stable display order, with its current
    // availability. Deterministic and total: the same state always yields the
    // same list, and every entry is either enabled or carries a reason.
    inline std::vector<CommandEntry> BuildCommandCatalog(CommandPaletteState const& state)
    {
        using detail::Make;
        std::vector<CommandEntry> entries;

        entries.push_back(Make(CommandId::FocusComposer, "Focus message composer",
            "Move keyboard focus to the Chat composer.", "",
            state.projectBound && !state.busy,
            state.projectBound ? "The composer is busy with the current submission."
                               : "Open a project first."));

        entries.push_back(Make(CommandId::OpenSearch, "Search saved messages",
            "Open the saved user-message search overlay.", "Ctrl+F",
            state.projectBound && !state.searchOpen,
            !state.projectBound ? "Open a project first."
                                : "The search overlay is already open."));

        if (state.pendingSubmission)
        {
            entries.push_back(Make(CommandId::ReconcileSend, "Reconcile Send",
                "Resolve the previous submission's unconfirmed outcome before retrying.",
                "", !state.busy,
                "The store is busy with the current operation."));
        }
        else
        {
            entries.push_back(Make(CommandId::SendMessage, "Send message",
                "Persist the current draft as one immutable contribution.", "Enter",
                state.projectBound && !state.busy && !state.projectClosed,
                !state.projectBound ? "Open a project first."
                    : state.projectClosed ? "Reopen the project before sending."
                                          : "The composer is busy with the current operation."));
        }

        entries.push_back(Make(CommandId::StartSessions, "Start three-CLI sessions",
            "Initialize the project-scoped Hermes, Kilo Code and Claude Code sessions.",
            "", state.projectBound && !state.sessionsStarted && !state.busy && !state.projectClosed,
            !state.projectBound ? "Open a project first."
                : state.projectClosed ? "Reopen the project first."
                : state.sessionsStarted ? "Sessions are already started."
                                        : "The current operation is still running."));

        entries.push_back(Make(CommandId::PauseSessions, "Pause sessions",
            "Pause the running sessions; Resume appears in their place.", "",
            state.sessionsStarted && !state.sessionsPaused,
            state.sessionsStarted ? "Sessions are already paused." : "Start the sessions first."));

        entries.push_back(Make(CommandId::ResumeSessions, "Resume sessions",
            "Resume the paused sessions.", "",
            state.sessionsStarted && state.sessionsPaused,
            state.sessionsStarted ? "Sessions are not paused." : "Start the sessions first."));

        entries.push_back(Make(CommandId::StopSessions, "Stop sessions",
            "Stop the sessions immediately; a later Start is required to run them again.",
            "", state.sessionsStarted,
            "Start the sessions first."));

        entries.push_back(Make(CommandId::ReopenProject, "Reopen project",
            "Reopen the closed project so new submissions are permitted.", "",
            state.projectBound && state.projectClosed,
            state.projectBound ? "The project is not closed." : "Open a project first."));

        entries.push_back(Make(CommandId::ShowActionCenterDetails, "Show Action Center details",
            "Describe every listed Action Center item from its owning record.", "",
            state.projectBound && !state.actionCenterDetailsOpen,
            !state.projectBound ? "Open a project first."
                                : "The Action Center details are already open."));

        entries.push_back(Make(CommandId::SwitchProject, "Switch project",
            "Return to project selection. The current view and draft are preserved.",
            "File > Switch Project", true));

        entries.push_back(Make(CommandId::ExitApplication, "Exit Mayasaba",
            "Close the application. Unsaved drafts remain recoverable.", "", true));

        return entries;
    }

    inline char AsciiLower(char c)
    {
        return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }

    // Case-insensitive subsequence match over the label and description. The
    // query's characters must appear in order, which admits "stset" for
    // "Start three-CLI sessions" without inventing fuzzy scores.
    inline bool MatchesCommandQuery(CommandEntry const& entry, std::string const& query)
    {
        if (query.empty()) return true;
        std::string const haystack = entry.labelEn + " " + entry.descriptionEn;
        std::size_t at = 0;
        for (char wanted : query)
        {
            if (wanted == ' ') continue;
            char const target = AsciiLower(wanted);
            while (at < haystack.size() && AsciiLower(haystack[at]) != target) ++at;
            if (at >= haystack.size()) return false;
            ++at;
        }
        return true;
    }

    // Filters the catalog, preserving catalog order, with a bounded result.
    inline std::vector<CommandEntry> FilterCommands(std::vector<CommandEntry> const& catalog,
                                                    std::string const& query,
                                                    std::size_t limit = 50)
    {
        std::vector<CommandEntry> out;
        for (auto const& entry : catalog)
        {
            if (out.size() >= limit) break;
            if (MatchesCommandQuery(entry, query)) out.push_back(entry);
        }
        return out;
    }
}
