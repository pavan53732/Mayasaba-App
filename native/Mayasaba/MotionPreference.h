#pragma once

// Motion permission observation, decided independently of the window.
//
// Why this exists: the window follows the Windows animation preference through
// UISettings.AnimationsEnabledChanged. A measured probe (see
// native/LOCAL-VALIDATION.md) showed that in this environment
// UISettings.AnimationsEnabled() reads the current preference live - it flipped
// True -> False -> True exactly with SPI_GETCLIENTAREAANIMATION - while the
// AnimationsEnabledChanged event was never delivered, in an STA thread with a
// DispatcherQueue and a message pump, for both same-process and cross-process
// changes. The OS still broadcasts WM_SETTINGCHANGE for the change, so the
// window observes that broadcast and re-reads the live value.
//
// The section filter is part of the decision, not an optimization:
// ApplyMotionPreference() also cancels and resets the search overlay's
// presentation, so re-reading on an unrelated preference change would disturb a
// surface the user is using. A named section that cannot carry the animation
// preference is therefore ignored.

#include <string_view>

namespace mayasaba::ui
{
    // `section` is the lParam section name of WM_SETTINGCHANGE (empty when the
    // sender did not name one). Only the generic broadcast and "VisualEffects"
    // - the section SystemParametersInfo sends for the animation setting - may
    // re-read the motion preference.
    inline bool ShouldReapplyMotionPreference(std::wstring_view section) noexcept
    {
        return section.empty() || section == L"VisualEffects";
    }
}
